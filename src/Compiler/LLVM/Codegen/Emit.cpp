#include "Compiler/LLVM/Codegen/Emit.h"

#include "Compiler/JobCount.h"
#include "Compiler/LLVM/Codegen/Backend.h"
#include "Compiler/LLVM/Codegen/Bitcode.h"
#include "Compiler/LLVM/Codegen/IsolatedEmit.h"
#include "Compiler/LLVM/Codegen/LibraryVisibility.h"
#include "Compiler/LLVM/Codegen/Partition.h"
#include "Compiler/LLVM/CodegenContext.h"
#include "Compiler/LLVM/CompilationUnit.h"
#include "Compiler/ModuleCache.h"
#include "Compiler/PhaseTimings.h"
#include "Compiler/ProgressReporter.h"
#include "Compiler/TargetSubtarget.h"

#include "AST/ASTModule.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace Compiler::LLVM
{

// ISel workers for a library unit. packing files around `__shared` does not shrink
// the shared object if that is what actually takes the time; 8 is a cap on machines
static constexpr size_t k_library_partitions = 8;

static bool host_bitcode_round_trip_works()
{
    // a Windows-hosted LLVM fails the same-process bitcode round-trip,
    // whatever the row emits
#if defined(_WIN32)
    return false;
#else
    return true;
#endif
}

static IsolatedEmitRequest make_isolated_request(
    std::string bitcode,
    std::filesystem::path object_path,
    const CodegenContext &ctx,
    const Compiler::Subtarget &sub,
    bool already_optimized,
    bool timings
)
{
    IsolatedEmitRequest request;
    request.bitcode = std::move(bitcode);
    request.object_path = std::move(object_path);
    request.triple = ctx.target_triple;
    request.cpu = sub.cpu;
    request.features = sub.features;
    request.codegen_opt = ctx.options.codegen_opt;
    request.pic = ctx.options.codegen.uses_pic();
    request.targeting_windows = ctx.targeting_windows();
    request.already_optimized = already_optimized;
    request.timings = timings;
    return request;
}

// every isolated job of one emit, started as soon as it is known: a library is optimized while the
// entry unit is still being split, and a piece compiles while the next one is materialized. jobs <= 1
// runs each one on this thread as it arrives
class EmitQueue
{
public:
    explicit EmitQueue(unsigned jobs) : _jobs(jobs)
    {
        if (jobs > 1) {
            _pool.emplace(llvm::hardware_concurrency(jobs));
        }
    }

    // a piece to compile. `bounded` holds this thread while 2 * jobs pieces wait for a worker, so the
    // bitcode not yet compiled stays bounded. never from a worker: a worker waiting on its own pool
    // could wait forever
    void emit(IsolatedEmitRequest request, bool bounded)
    {
        if (!_pool) {
            finished(emit_isolated_unit(request));
            return;
        }

        {
            std::unique_lock<std::mutex> lock(_mutex);
            if (bounded) {
                _started.wait(lock, [&] { return _waiting < 2 * static_cast<size_t>(_jobs); });
            }
            _waiting++;
        }

        auto shared = std::make_shared<IsolatedEmitRequest>(std::move(request));
        _pool->async([this, shared] {
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _waiting--;
            }
            _started.notify_all();

            IsolatedEmitResult result = emit_isolated_unit(*shared);
            // the bitcode goes with the job, not with the emit
            shared->bitcode = std::string();
            finished(std::move(result));
        });
    }

    // any other job: a library's split, which emits its own pieces
    void run(std::function<void()> work)
    {
        if (!_pool) {
            work();
            return;
        }

        _pool->async(std::move(work));
    }

    // a job that did not compile anything but was timed
    void finished(IsolatedEmitResult result)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _results.push_back(std::move(result));
    }

    // waits for every job, then times them. false when one failed, with its error printed
    bool finish()
    {
        if (_pool) {
            _pool->wait();
        }

        Compiler::PhaseTimings &clock = Compiler::PhaseTimings::instance();

        for (const IsolatedEmitResult &result : _results) {
            if (!result.ok) {
                Compiler::ProgressReporter::instance().suspend();
                llvm::errs() << result.error << "\n";
                return false;
            }

            clock.record("optimize", result.optimize_ms);
            clock.record("machine code", result.isel_ms);

            clock.record_slowest("optimize", result.slowest_optimize);
            clock.record_slowest("machine code", result.slowest_isel);
        }

        return true;
    }

private:
    unsigned _jobs = 1;
    std::mutex _mutex;
    std::condition_variable _started;
    size_t _waiting = 0;
    std::vector<IsolatedEmitResult> _results;
    // last, so it is joined before anything its jobs touch goes
    std::optional<llvm::DefaultThreadPool> _pool;
};

// the object paths of `parts`, one per distinct hash, in partition order. each miss is materialized
// and handed to `emit`, the largest first, so the longest compile is not the last one to start
static std::vector<std::filesystem::path> partition_pieces(
    const CmpUnit &unit,
    llvm::Module &module,
    const std::vector<UnitPartition> &parts,
    const std::filesystem::path &dest,
    const std::function<void(std::filesystem::path, std::string)> &emit
)
{
    std::vector<std::filesystem::path> pieces;
    std::vector<const UnitPartition *> misses;
    std::unordered_set<std::string> seen;

    for (const UnitPartition &part : parts) {
        if (!seen.insert(part.hex).second) {
            continue;
        }

        std::filesystem::path object = dest.parent_path() / ("p." + part.hex + ".o");
        if (!Compiler::cached_object_is_hit(object)) {
            misses.push_back(&part);
        }

        pieces.push_back(std::move(object));
    }

    if (misses.empty()) {
        return pieces;
    }

    std::stable_sort(misses.begin(), misses.end(), [](const UnitPartition *a, const UnitPartition *b) {
        return a->weight > b->weight;
    });

    // a warm build with no miss reads none of it
    const PartitionIndex index = index_partitions(unit, module);

    for (const UnitPartition *part : misses) {
        emit(dest.parent_path() / ("p." + part->hex + ".o"), materialize_partition(module, *part, index));
    }

    return pieces;
}

// a library unit, optimized whole and then split, in a worker's own LLVMContext: splitting first
// loses inlining across its files, and ISel is the half that fans out
struct LibrarySplitRequest
{
    CmpUnit *unit = nullptr;
    // the whole unit, to its own object
    IsolatedEmitRequest whole;
    // index into emit_unit_objects' outputs
    size_t output = 0;
};

// reads `request.unit` and writes nothing beside another worker: Partition reads the unit's
// settled homes by name, never its AST. answers the library's object paths; its misses go to `queue`
static std::vector<std::filesystem::path> split_library_unit(
    LibrarySplitRequest &request,
    const PartitionEnv &env,
    EmitQueue &queue
)
{
    IsolatedEmitResult prepared;
    llvm::LLVMContext context;
    IsolatedModule loaded;

    const bool ok = load_isolated_module(request.whole, context, loaded, prepared);
    // the unit's IR is in `loaded` now
    request.whole.bitcode = std::string();

    if (!ok) {
        queue.finished(std::move(prepared));
        return {};
    }

    // compiled already, and only timed here
    prepared.isel_ms = 0.0;
    queue.finished(prepared);

    // nothing optimizes a piece after this, so no piece carries a copy for an inliner
    const std::vector<UnitPartition> parts =
        partition_unit(*request.unit, *loaded.module, env, k_library_partitions, false);

    auto emit = [&](std::filesystem::path object, std::string bitcode) {
        IsolatedEmitRequest piece = request.whole;
        piece.bitcode = std::move(bitcode);
        piece.object_path = std::move(object);
        piece.already_optimized = true;
        queue.emit(std::move(piece), false);
    };

    if (parts.size() < 2) {
        emit(request.whole.object_path, bitcode_of(*loaded.module));
        return { request.whole.object_path };
    }

    return partition_pieces(*request.unit, *loaded.module, parts, request.whole.object_path, emit);
}

bool emit_unit_objects(
    CodegenContext &ctx,
    Backend &backend,
    const std::function<std::filesystem::path(const std::string &)> &object_for,
    std::vector<std::filesystem::path> &out_objects
)
{
    Compiler::ScopedPhase phase("emit objects");

    // before partition and before an isolated snapshot, so every object of a
    // native library is hidden-except-export even when prepare_unit runs in a
    // worker that never sees this Backend
    if (ctx.options.codegen.is_native_library()) {
        hide_non_exported_symbols(ctx);
    }

    const unsigned jobs = Compiler::job_count();
    const Compiler::Subtarget sub = backend.subtarget();
    const bool timings = Compiler::PhaseTimings::instance().enabled();

    PartitionEnv env;
    env.triple = ctx.target_triple;
    env.cpu = sub.cpu;
    env.features = sub.features;
    env.no_optimize = ctx.options.no_optimize();
    env.targeting_windows = ctx.targeting_windows();
    env.cross = ctx.options.codegen.is_cross();
    env.echoc_lld = ctx.options.codegen.links_with_echoc_lld();
    env.exec_model = Compiler::exec_model_environment(ctx.options.codegen);

    struct Output
    {
        std::filesystem::path dest;
        std::vector<std::filesystem::path> pieces;
        CmpUnit *whole = nullptr;
    };

    std::vector<Output> outputs;
    EmitQueue queue(jobs);

    // a split library's object paths, filled by its job. a deque so a job's slot never moves
    std::deque<LibrarySplitRequest> libraries;
    std::deque<std::vector<std::filesystem::path>> library_pieces;

    for (auto &cmp_unit : ctx.cmp_units) {
        if (!cmp_unit->llvm_module) {
            continue;
        }

        Output output;
        output.dest = object_for(cmp_unit->homes.module_name);

        const bool can_split = can_join_relocatable(env)
            && cmp_unit->homes.settled
            && !cmp_unit->optimized
            && !cmp_unit->merged
            && !ctx.options.debug_info;

        // a library is optimized whole, then only ISel fans out: split earlier and you lose inlining.
        // both happen in split_library_unit, on a worker, while this thread goes on to the next unit
        if (can_split && cmp_unit->homes.module_name != ctx.entry_module_name) {
            LibrarySplitRequest &request = libraries.emplace_back();
            std::vector<std::filesystem::path> &pieces = library_pieces.emplace_back();
            request.unit = cmp_unit.get();
            request.whole = make_isolated_request(
                bitcode_of(*cmp_unit->llvm_module), output.dest, ctx, sub, false, timings);
            request.output = outputs.size();

            cmp_unit->llvm_module.reset();
            cmp_unit->optimized = true;

            queue.run([&request, &pieces, &env, &queue] {
                pieces = split_library_unit(request, env, queue);
            });

            outputs.push_back(std::move(output));
            continue;
        }

        // wall time, on this thread. the workers compile what it hands them as it goes
        std::optional<Compiler::ScopedPhase> split_phase;
        std::vector<UnitPartition> parts;
        if (can_split) {
            split_phase.emplace("split entry");
            // the entry unit's pieces are optimized after the split, unless nothing is. see partition_unit
            parts = partition_unit(*cmp_unit, *cmp_unit->llvm_module, env, 0, !env.no_optimize);
        }

        if (parts.size() >= 2) {
            output.pieces = partition_pieces(
                *cmp_unit, *cmp_unit->llvm_module, parts, output.dest,
                [&](std::filesystem::path object, std::string bitcode) {
                    queue.emit(make_isolated_request(std::move(bitcode), std::move(object), ctx, sub, false, timings), true);
                });

            cmp_unit->llvm_module.reset();
            cmp_unit->optimized = true;
        }
        else {
            output.pieces.push_back(output.dest);
            output.whole = cmp_unit.get();
        }

        outputs.push_back(std::move(output));
    }

    std::vector<Output *> live;
    for (Output &output : outputs) {
        if (output.whole != nullptr) {
            live.push_back(&output);
        }
    }

    // a single live module, or `ECO_JOBS=1`, stays in this LLVMContext. the bitcode
    // round-trip is the cost; a queue would keep one item on this thread either way.
    // the row says whether the target snapshots; the host check is this process's LLVM
    const bool in_memory =
        !host_bitcode_round_trip_works()
        || !ctx.options.codegen.snapshots_bitcode()
        || live.size() <= 1
        || jobs <= 1;

    if (in_memory) {
        for (Output *output : live) {
            {
                Compiler::ScopedPhase optimize("optimize");
                backend.prepare_unit_for_emission(*output->whole);
            }

            {
                Compiler::ScopedPhase machine_code("machine code");

                if (!backend.emit_object(*output->whole, output->dest)) {
                    queue.finish();
                    return false;
                }
            }
        }
    }
    else {
        for (Output *output : live) {
            queue.emit(make_isolated_request(
                bitcode_of(*output->whole->llvm_module), output->dest, ctx, sub,
                output->whole->optimized, timings), true);
            output->whole->llvm_module.reset();
            output->whole->optimized = true;
        }
    }

    {
        // what is left of the workers' compile once this thread has nothing more to hand them
        Compiler::ScopedPhase compile_phase("compile wait");
        if (!queue.finish()) {
            return false;
        }
    }

    for (size_t i = 0; i < libraries.size(); i++) {
        outputs[libraries[i].output].pieces = std::move(library_pieces[i]);
    }

    Compiler::ScopedPhase join_phase("join");
    for (Output &output : outputs) {
        if (output.pieces.size() != 1 || output.pieces[0] != output.dest) {
            std::string error;

            if (!join_relocatable(output.pieces, output.dest, env, error)) {
                llvm::errs() << error << "\n";
                return false;
            }
        }

        out_objects.push_back(output.dest);
    }

    return true;
}

};
