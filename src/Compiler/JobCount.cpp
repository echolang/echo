#include "Compiler/JobCount.h"

#include "AST/ASTValueType.h"

#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/Threading.h>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <thread>
#include <vector>

unsigned Compiler::job_count()
{
    if (const char *spelled = std::getenv("ECO_JOBS")) {
        char *end = nullptr;
        const unsigned long parsed = std::strtoul(spelled, &end, 10);

        if (end != spelled && *end == '\0' && parsed >= 1 && parsed <= 1024) {
            return static_cast<unsigned>(parsed);
        }
    }

    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

void Compiler::run_jobs(unsigned jobs, size_t count, const std::function<void(size_t)> &work)
{
    if (count == 0) {
        return;
    }

    if (count == 1 || jobs <= 1) {
        for (size_t i = 0; i < count; i++) {
            work(i);
        }

        return;
    }

    llvm::DefaultThreadPool pool(llvm::hardware_concurrency(jobs));

    for (size_t i = 0; i < count; i++) {
        pool.async([&work, i] {
            work(i);
        });
    }

    pool.wait();
}

size_t Compiler::share_count(size_t count, size_t a_share)
{
    const size_t jobs = job_count();

    // several for each thread, since one of a few long items would leave the others waiting
    return jobs == 1 ? 1 : std::clamp<size_t>(count / a_share, 1, jobs * 4);
}

void Compiler::run_shares(size_t count, size_t shares, const std::function<void(size_t, size_t, size_t)> &work)
{
    std::vector<std::exception_ptr> thrown(shares);
    const unsigned pointer_size = AST::target_pointer_size();

    run_jobs(job_count(), shares, [&](size_t share) {
        const AST::PointerSizeScope scope(pointer_size);

        try {
            work(share, count * share / shares, count * (share + 1) / shares);
        }
        catch (...) {
            thrown[share] = std::current_exception();
        }
    });

    for (const std::exception_ptr &exception : thrown) {
        if (exception != nullptr) {
            std::rethrow_exception(exception);
        }
    }
}
