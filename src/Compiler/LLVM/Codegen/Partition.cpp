#include "Compiler/LLVM/Codegen/Partition.h"

#include "Compiler/LLVM/Codegen/Bitcode.h"
#include "Compiler/LLVM/Codegen/PartitionHash.h"
#include "Compiler/LLVM/CodegenContext.h"
#include "Compiler/LLVM/CompilationUnit.h"
#include "Compiler/Fnv.h"
#include "AST/ASTFile.h"
#include "AST/ASTModule.h"
#include "AST/FunctionDeclNode.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DebugProgramInstruction.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/GlobalIFunc.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <optional>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include <fmt/core.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{

constexpr unsigned k_inline_instruction_limit = 64;

// ECO_VERIFY_PARTITIONS=1 runs the IR verifier over every materialized partition
bool verify_partitions()
{
    static const bool on = [] {
        const char *value = std::getenv("ECO_VERIFY_PARTITIONS");
        return value != nullptr && std::string(value) == "1";
    }();
    return on;
}

bool is_inline_worthy(const llvm::Function &function)
{
    if (function.isDeclaration()) {
        return false;
    }

    if (function.hasFnAttribute(llvm::Attribute::InlineHint)
        || function.hasFnAttribute(llvm::Attribute::AlwaysInline)) {
        return true;
    }

    unsigned count = 0;

    for (const llvm::BasicBlock &block : function) {
        count += block.size();
        if (count > k_inline_instruction_limit) {
            return false;
        }
    }

    return count > 0;
}

bool is_odr_linkage(const llvm::GlobalValue &global)
{
    return global.hasLinkOnceODRLinkage() || global.hasWeakODRLinkage();
}

bool is_llvm_global_name(llvm::StringRef name)
{
    return name.starts_with("llvm.");
}

void consider_value(
    llvm::Value *value,
    std::unordered_set<const llvm::GlobalValue *> &needed,
    std::vector<llvm::GlobalValue *> &work
)
{
    auto *global = llvm::dyn_cast_or_null<llvm::GlobalValue>(value);
    if (global == nullptr) {
        return;
    }

    if (needed.insert(global).second) {
        work.push_back(global);
    }
}

void walk_constant(
    llvm::Constant *constant,
    std::unordered_set<const llvm::GlobalValue *> &needed,
    std::vector<llvm::GlobalValue *> &work
)
{
    if (constant == nullptr) {
        return;
    }

    consider_value(constant, needed, work);

    // a global is walked once, from the worklist: recursing into its initializer here never
    // ends when globals point at each other
    if (llvm::isa<llvm::GlobalValue>(constant)) {
        return;
    }

    for (llvm::Value *operand : constant->operand_values()) {
        if (auto *inner = llvm::dyn_cast<llvm::Constant>(operand)) {
            walk_constant(inner, needed, work);
        }
    }
}

void walk_metadata(
    const llvm::Metadata *metadata,
    std::unordered_set<const llvm::GlobalValue *> &needed,
    std::vector<llvm::GlobalValue *> &work,
    llvm::DenseSet<const llvm::Metadata *> &seen
)
{
    if (metadata == nullptr || !seen.insert(metadata).second) {
        return;
    }

    if (auto *value = llvm::dyn_cast<llvm::ValueAsMetadata>(metadata)) {
        if (auto *constant = llvm::dyn_cast<llvm::Constant>(value->getValue())) {
            walk_constant(constant, needed, work);
        }

        return;
    }

    // a debug record's location list is no MDNode
    if (auto *list = llvm::dyn_cast<llvm::DIArgList>(metadata)) {
        for (const llvm::ValueAsMetadata *argument : list->getArgs()) {
            walk_metadata(argument, needed, work, seen);
        }

        return;
    }

    if (auto *node = llvm::dyn_cast<llvm::MDNode>(metadata)) {
        for (const llvm::MDOperand &operand : node->operands()) {
            walk_metadata(operand.get(), needed, work, seen);
        }
    }
}

// the globals reachable from `roots`. `enters(global)` says whether the walk goes on into what
// `global` holds (a body, an initializer, an aliasee) or stops at it: a partition only needs the
// signature of what it declares, so it enters only what it defines. walking every body reachable
// made each file's partition walk most of the program, once per partition
template <typename Enters>
void walk_reachable(
    const std::vector<llvm::GlobalValue *> &roots,
    std::unordered_set<const llvm::GlobalValue *> &needed,
    const Enters &enters
)
{
    std::vector<llvm::GlobalValue *> work;

    for (llvm::GlobalValue *global : roots) {
        if (needed.insert(global).second) {
            work.push_back(global);
        }
    }

    while (!work.empty()) {
        llvm::GlobalValue *global = work.back();
        work.pop_back();

        if (!enters(global)) {
            continue;
        }

        if (auto *function = llvm::dyn_cast<llvm::Function>(global)) {
            if (function->isDeclaration()) {
                continue;
            }

            if (function->hasPersonalityFn()) {
                walk_constant(function->getPersonalityFn(), needed, work);
            }

            if (function->hasPrefixData()) {
                walk_constant(function->getPrefixData(), needed, work);
            }

            if (function->hasPrologueData()) {
                walk_constant(function->getPrologueData(), needed, work);
            }

            llvm::DenseSet<const llvm::Metadata *> md_seen;

            for (llvm::BasicBlock &block : *function) {
                for (llvm::Instruction &instruction : block) {
                    for (llvm::Value *operand : instruction.operand_values()) {
                        if (auto *constant = llvm::dyn_cast<llvm::Constant>(operand)) {
                            walk_constant(constant, needed, work);
                        }
                        else if (auto *wrapped = llvm::dyn_cast<llvm::MetadataAsValue>(operand)) {
                            // `call @llvm.x(metadata ptr @g)` names @g only through metadata
                            walk_metadata(wrapped->getMetadata(), needed, work, md_seen);
                        }
                        else {
                            consider_value(operand, needed, work);
                        }
                    }

                    llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> attached;
                    instruction.getAllMetadata(attached);

                    for (const auto &item : attached) {
                        walk_metadata(item.second, needed, work, md_seen);
                    }

                    // a debug record is no operand, and its location may be a global
                    for (llvm::DbgVariableRecord &record : llvm::filterDbgVars(instruction.getDbgRecordRange())) {
                        walk_metadata(record.getRawLocation(), needed, work, md_seen);
                        if (record.isDbgAssign()) {
                            walk_metadata(record.getRawAddress(), needed, work, md_seen);
                        }
                    }
                }
            }
        }
        else if (auto *variable = llvm::dyn_cast<llvm::GlobalVariable>(global)) {
            if (variable->hasInitializer()) {
                walk_constant(variable->getInitializer(), needed, work);
            }
        }
        else if (auto *alias = llvm::dyn_cast<llvm::GlobalAlias>(global)) {
            walk_constant(alias->getAliasee(), needed, work);
        }
        else if (auto *ifunc = llvm::dyn_cast<llvm::GlobalIFunc>(global)) {
            if (ifunc->getResolver()) {
                walk_constant(ifunc->getResolver(), needed, work);
            }
        }

        // what is attached to the global itself goes with it into the clone
        llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> own;
        if (auto *object = llvm::dyn_cast<llvm::GlobalObject>(global)) {
            object->getAllMetadata(own);
        }

        llvm::DenseSet<const llvm::Metadata *> own_seen;
        for (const auto &item : own) {
            walk_metadata(item.second, needed, work, own_seen);
        }
    }
}

std::unordered_set<const llvm::GlobalValue *> reachable_from_impl(
    const std::vector<llvm::GlobalValue *> &roots
)
{
    std::unordered_set<const llvm::GlobalValue *> needed;
    walk_reachable(roots, needed, [](const llvm::GlobalValue *) { return true; });
    return needed;
}

void canonicalize_unnamed_locals(llvm::Module &module)
{
    for (llvm::GlobalVariable &global : module.globals()) {
        if (!global.hasLocalLinkage() || global.hasName()) {
            continue;
        }

        std::string printed;
        llvm::raw_string_ostream stream(printed);

        if (global.hasInitializer()) {
            global.getInitializer()->print(stream);
        }

        stream.flush();
        const uint64_t digest = Compiler::fnv1a64(printed, Compiler::k_fnv_offset_basis);
        global.setName(fmt::format("g.{}", Compiler::to_hex(digest)));
    }
}

void drop_unused_declarations(llvm::Module &module)
{
    bool changed = true;

    while (changed) {
        changed = false;
        std::vector<llvm::GlobalValue *> drop;

        for (llvm::Function &function : module) {
            if (function.isDeclaration() && function.use_empty()) {
                drop.push_back(&function);
            }
        }

        for (llvm::GlobalVariable &global : module.globals()) {
            if (global.isDeclaration() && global.use_empty() && !is_llvm_global_name(global.getName())) {
                drop.push_back(&global);
            }
        }

        for (llvm::GlobalValue *global : drop) {
            global->eraseFromParent();
            changed = true;
        }
    }
}

void keep_odr_from_dce(llvm::Module &module)
{
    // GlobalDCE drops unreferenced `linkonce_odr`. pin them in `llvm.compiler.used`
    // so a this-module copy constructor whose only calls sit in another file survives
    llvm::SmallVector<llvm::GlobalValue *, 8> keep;

    auto consider = [&](llvm::GlobalValue &global) {
        if (global.isDeclaration() || global.hasLocalLinkage() || global.hasExternalLinkage()) {
            return;
        }

        // an inline copy is there to be dropped
        if (global.hasAvailableExternallyLinkage()) {
            return;
        }

        if (is_llvm_global_name(global.getName())) {
            return;
        }

        keep.push_back(&global);
    };

    for (llvm::Function &function : module) {
        consider(function);
    }

    for (llvm::GlobalVariable &global : module.globals()) {
        consider(global);
    }

    for (llvm::GlobalAlias &alias : module.aliases()) {
        consider(alias);
    }

    if (!keep.empty()) {
        llvm::appendToCompilerUsed(module, keep);
    }
}

void keep_module_flags_only(llvm::Module &module)
{
    std::vector<llvm::NamedMDNode *> drop;

    for (llvm::NamedMDNode &named : module.named_metadata()) {
        if (named.getName() != "llvm.module.flags") {
            drop.push_back(&named);
        }
    }

    for (llvm::NamedMDNode *named : drop) {
        named->eraseFromParent();
    }
}

// every defined function's home, read off the unit's settled homes by symbol: its file, else its
// `__shared` bucket past the files. a body the optimizer minted is in no table and hashes its name
std::unordered_map<const llvm::Function *, uint32_t> function_homes(
    const Compiler::LLVM::CmpUnit &unit,
    llvm::Module &module
)
{
    std::unordered_map<const llvm::Function *, uint32_t> home_of;
    const uint32_t files = static_cast<uint32_t>(unit.homes.files.size());

    for (llvm::Function &function : module) {
        if (function.isDeclaration()) {
            continue;
        }

        const std::string name(function.getName());

        auto file = unit.homes.file_of.find(name);
        if (file != unit.homes.file_of.end()) {
            home_of[&function] = file->second;
            continue;
        }

        auto bucket = unit.homes.bucket_of.find(name);
        home_of[&function] = files + (bucket != unit.homes.bucket_of.end()
            ? bucket->second
            : Compiler::LLVM::shared_bucket_for(name));
    }

    return home_of;
}

using Compiler::LLVM::Definition;

Definition definition_of(
    const llvm::GlobalValue *global,
    const std::unordered_set<const llvm::GlobalValue *> &needed,
    const std::unordered_map<const llvm::Function *, uint32_t> &home_of,
    const std::vector<uint32_t> &group_files,
    bool group_shared,
    bool clone_inline
)
{
    if (needed.find(global) == needed.end()) {
        return Definition::t_declared;
    }

    if (global->hasLocalLinkage()) {
        return Definition::t_defined;
    }

    auto *function = llvm::dyn_cast<llvm::Function>(global);
    std::optional<uint32_t> home;

    if (function != nullptr) {
        auto found = home_of.find(function);
        if (found != home_of.end()) {
            home = found->second;
        }
    }

    const bool home_is_here = !home.has_value()
        ? group_shared
        : std::find(group_files.begin(), group_files.end(), *home) != group_files.end();

    if (home_is_here) {
        return Definition::t_defined;
    }

    if (function == nullptr && is_odr_linkage(*global)) {
        return Definition::t_defined;
    }

    // after the arms that define: a body whose home is this partition is never also a copy
    if (clone_inline && function != nullptr && is_odr_linkage(*function) && is_inline_worthy(*function)) {
        return Definition::t_inline_copy;
    }

    return Definition::t_declared;
}

std::vector<llvm::GlobalValue *> roots_from_names(
    llvm::Module &module,
    const std::vector<std::string> &names
)
{
    std::vector<llvm::GlobalValue *> roots;
    roots.reserve(names.size());

    for (const std::string &name : names) {
        if (llvm::GlobalValue *global = module.getNamedValue(name)) {
            roots.push_back(global);
        }
    }

    return roots;
}

// what a partition of `files` holds: every global it defines, entered, and every global those
// reference, as a leaf. the same set partition_unit hashes and materialize_partition clones
std::unordered_set<const llvm::GlobalValue *> needed_by(
    const std::vector<llvm::GlobalValue *> &roots,
    const std::unordered_map<const llvm::Function *, uint32_t> &home_of,
    const std::vector<uint32_t> &files,
    bool shared,
    bool clone_inline
)
{
    std::unordered_set<const llvm::GlobalValue *> needed;

    walk_reachable(roots, needed, [&](const llvm::GlobalValue *global) {
        return definition_of(global, needed, home_of, files, shared, clone_inline) != Definition::t_declared;
    });

    return needed;
}

void copy_comdat(llvm::GlobalObject &to, const llvm::GlobalObject &from)
{
    if (const llvm::Comdat *comdat = from.getComdat()) {
        llvm::Comdat *copy = to.getParent()->getOrInsertComdat(comdat->getName());
        copy->setSelectionKind(comdat->getSelectionKind());
        to.setComdat(copy);
    }
}

// asked by the mapper about every value `vmap` lacks, before it maps a global to itself. a global
// asked about is one needed_by missed, and the clone would point into the source module
struct MissedGlobals final : llvm::ValueMaterializer
{
    const llvm::GlobalValue *first = nullptr;

    llvm::Value *materialize(llvm::Value *value) override
    {
        if (first == nullptr) {
            first = llvm::dyn_cast<llvm::GlobalValue>(value);
        }

        return nullptr;
    }
};

// llvm::CloneModule restricted to `needed`, in module order. CloneModule makes a declaration of
// every global of the source and copies every named metadata; on the entry unit that is the whole
// program once per partition. `needed` is closed under reference for what `define` says is
// defined (needed_by), so every value a cloned body or initializer names is in `vmap`. null when
// the module holds something this does not clone (an ifunc) or a body names a global `needed`
// lacks, and the caller uses CloneModule
std::unique_ptr<llvm::Module> clone_needed(
    const llvm::Module &module,
    const std::vector<const llvm::GlobalValue *> &ordered,
    const std::function<bool(const llvm::GlobalValue *)> &define,
    llvm::ValueToValueMapTy &vmap
)
{
    for (const llvm::GlobalValue *global : ordered) {
        if (llvm::isa<llvm::GlobalIFunc>(global)) {
            return nullptr;
        }
    }

    auto clone = std::make_unique<llvm::Module>(module.getModuleIdentifier(), module.getContext());
    clone->setSourceFileName(module.getSourceFileName());
    clone->setDataLayout(module.getDataLayout());
    clone->setTargetTriple(module.getTargetTriple());
    clone->setModuleInlineAsm(module.getModuleInlineAsm());
    clone->IsNewDbgInfoFormat = module.IsNewDbgInfoFormat;

    MissedGlobals missed;

    // every global first, as CloneModule does, so initializers and bodies can name any of them
    for (const llvm::GlobalValue *global : ordered) {
        if (const auto *variable = llvm::dyn_cast<llvm::GlobalVariable>(global)) {
            auto *copy = new llvm::GlobalVariable(
                *clone, variable->getValueType(), variable->isConstant(), variable->getLinkage(),
                nullptr, variable->getName(), nullptr, variable->getThreadLocalMode(),
                variable->getType()->getAddressSpace());
            copy->copyAttributesFrom(variable);
            vmap[variable] = copy;
        }
    }

    for (const llvm::GlobalValue *global : ordered) {
        if (const auto *function = llvm::dyn_cast<llvm::Function>(global)) {
            llvm::Function *copy = llvm::Function::Create(
                llvm::cast<llvm::FunctionType>(function->getValueType()), function->getLinkage(),
                function->getAddressSpace(), function->getName(), clone.get());
            copy->copyAttributesFrom(function);
            vmap[function] = copy;
        }
    }

    for (const llvm::GlobalValue *global : ordered) {
        const auto *alias = llvm::dyn_cast<llvm::GlobalAlias>(global);
        if (alias == nullptr) {
            continue;
        }

        if (!define(alias)) {
            // an alias is no external reference: a declaration of what it names stands in
            llvm::GlobalValue *stand_in = nullptr;

            if (alias->getValueType()->isFunctionTy()) {
                stand_in = llvm::Function::Create(
                    llvm::cast<llvm::FunctionType>(alias->getValueType()), llvm::GlobalValue::ExternalLinkage,
                    alias->getAddressSpace(), alias->getName(), clone.get());
            }
            else {
                stand_in = new llvm::GlobalVariable(
                    *clone, alias->getValueType(), false, llvm::GlobalValue::ExternalLinkage, nullptr,
                    alias->getName(), nullptr, alias->getThreadLocalMode(), alias->getType()->getAddressSpace());
            }

            vmap[alias] = stand_in;
            continue;
        }

        auto *copy = llvm::GlobalAlias::create(
            alias->getValueType(), alias->getType()->getPointerAddressSpace(), alias->getLinkage(),
            alias->getName(), clone.get());
        copy->copyAttributesFrom(alias);
        vmap[alias] = copy;
    }

    for (const llvm::GlobalValue *global : ordered) {
        const auto *variable = llvm::dyn_cast<llvm::GlobalVariable>(global);
        if (variable == nullptr) {
            continue;
        }

        auto *copy = llvm::cast<llvm::GlobalVariable>(vmap[variable]);

        if (variable->isDeclaration()) {
            continue;
        }

        if (!define(variable)) {
            copy->setLinkage(llvm::GlobalValue::ExternalLinkage);
            continue;
        }

        llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 1> attached;
        variable->getAllMetadata(attached);
        for (const auto &item : attached) {
            copy->addMetadata(item.first, *llvm::MapMetadata(item.second, vmap, llvm::RF_None, nullptr, &missed));
        }

        if (variable->hasInitializer()) {
            copy->setInitializer(llvm::MapValue(variable->getInitializer(), vmap, llvm::RF_None, nullptr, &missed));
        }

        copy_comdat(*copy, *variable);
    }

    for (const llvm::GlobalValue *global : ordered) {
        const auto *function = llvm::dyn_cast<llvm::Function>(global);
        if (function == nullptr) {
            continue;
        }

        auto *copy = llvm::cast<llvm::Function>(vmap[function]);

        if (function->isDeclaration()) {
            continue;
        }

        if (!define(function)) {
            copy->setLinkage(llvm::GlobalValue::ExternalLinkage);
            copy->setPersonalityFn(nullptr);
            continue;
        }

        auto argument = copy->arg_begin();
        for (const llvm::Argument &original : function->args()) {
            argument->setName(original.getName());
            vmap[&original] = &*argument++;
        }

        llvm::SmallVector<llvm::ReturnInst *, 8> returns;
        llvm::CloneFunctionInto(
            copy, function, vmap, llvm::CloneFunctionChangeType::ClonedModule, returns, "", nullptr, nullptr, &missed);

        if (function->hasPersonalityFn()) {
            copy->setPersonalityFn(llvm::MapValue(function->getPersonalityFn(), vmap, llvm::RF_None, nullptr, &missed));
        }

        copy_comdat(*copy, *function);
    }

    for (const llvm::GlobalValue *global : ordered) {
        const auto *alias = llvm::dyn_cast<llvm::GlobalAlias>(global);
        if (alias == nullptr || !define(alias)) {
            continue;
        }

        if (const llvm::Constant *aliasee = alias->getAliasee()) {
            llvm::cast<llvm::GlobalAlias>(vmap[alias])->setAliasee(llvm::MapValue(aliasee, vmap, llvm::RF_None, nullptr, &missed));
        }
    }

    // keep_module_flags_only drops every other named metadata from a piece anyway
    if (const llvm::NamedMDNode *flags = module.getModuleFlagsMetadata()) {
        llvm::NamedMDNode *copy = clone->getOrInsertModuleFlagsMetadata();
        for (const llvm::MDNode *flag : flags->operands()) {
            copy->addOperand(llvm::MapMetadata(flag, vmap, llvm::RF_None, nullptr, &missed));
        }
    }

    if (missed.first != nullptr) {
        if (verify_partitions()) {
            llvm::errs() << "partition clone names '" << missed.first->getName() << "', which it does not hold\n";
            std::abort();
        }

        return nullptr;
    }

    return clone;
}

struct Group
{
    std::string label;
    std::vector<uint32_t> files;
    std::vector<llvm::GlobalValue *> roots;
    bool shared = false;
};

size_t group_weight(const Group &group)
{
    size_t instructions = 0;

    for (const llvm::GlobalValue *root : group.roots) {
        if (const auto *function = llvm::dyn_cast<llvm::Function>(root)) {
            instructions += function->getInstructionCount();
        }
    }

    return instructions;
}

// merge file/`__shared` groups into at most `max_groups` bins. packing files around
// `__shared` does not shrink the shared object if that is what actually takes the time
void pack_groups(std::vector<Group> &groups, size_t max_groups)
{
    if (max_groups == 0 || groups.size() <= max_groups) {
        return;
    }

    std::vector<std::pair<size_t, size_t>> order;
    for (size_t i = 0; i < groups.size(); i++) {
        order.emplace_back(group_weight(groups[i]), i);
    }

    std::stable_sort(order.begin(), order.end(), [](const auto &a, const auto &b) {
        return a.first > b.first;
    });

    std::vector<Group> bins(max_groups);
    std::vector<size_t> load(max_groups, 0);

    for (const auto &[weight, index] : order) {
        const size_t bin = static_cast<size_t>(
            std::min_element(load.begin(), load.end()) - load.begin());
        Group &into = bins[bin];
        Group &from = groups[index];

        into.label += (into.label.empty() ? "" : "+") + from.label;
        into.files.insert(into.files.end(), from.files.begin(), from.files.end());
        into.roots.insert(into.roots.end(), from.roots.begin(), from.roots.end());
        into.shared = into.shared || from.shared;
        load[bin] += weight;
    }

    bins.erase(
        std::remove_if(bins.begin(), bins.end(), [](const Group &bin) { return bin.roots.empty(); }),
        bins.end());

    groups = std::move(bins);
}

};

uint32_t Compiler::LLVM::shared_bucket_for(const std::string &family)
{
    return static_cast<uint32_t>(Compiler::fnv1a64(family, Compiler::k_fnv_offset_basis) % k_shared_buckets);
}

void Compiler::LLVM::settle_unit_homes(CmpUnit &unit, const CodegenContext &ctx)
{
    UnitHomes &homes = unit.homes;
    homes = UnitHomes();

    if (unit.ast_module == nullptr) {
        return;
    }

    homes.settled = true;
    homes.module_name = unit.ast_module->name;

    std::unordered_map<const AST::File *, uint32_t> index_of;
    std::optional<uint32_t> entry_home;

    for (AST::File &file : unit.ast_module->files()) {
        const uint32_t index = static_cast<uint32_t>(homes.files.size());
        index_of[&file] = index;
        homes.files.push_back(file.get_path());

        if (!entry_home && !ctx.entry_file.empty() && file.get_path() == ctx.entry_file) {
            entry_home = index;
        }
    }

    if (!entry_home && !homes.files.empty()) {
        entry_home = 0;
    }

    const FunctionTable &table = unit.function_table;

    for (function_id_t id = 1; id < table.size(); id++) {
        const std::string &name = table.get_function_name(id);

        // a later push of one name replaces the earlier one, as get_function_id_by_name answers
        if (table.get_function_id_by_name(name) != id) {
            continue;
        }

        const AST::FunctionDeclNode *decl = table.get_function(id).ast_funcdecl;
        if (decl == nullptr) {
            continue;
        }

        AST::File *file = ctx.file_of(decl);
        if (file != nullptr && file->module == unit.ast_module) {
            homes.file_of[name] = index_of.at(file);
            continue;
        }

        // a member of an instance stays beside the instance's other members, and a generic free
        // function beside the others stamped for its first argument: `stable<Item, L>` calls
        // `stable_rec<Item, L>`, which the inliner loses across buckets
        if (decl->owner_type != nullptr) {
            homes.bucket_of[name] = shared_bucket_for(decl->owner_type->mangled_token());
        }
        else if (decl->template_ref != nullptr && !decl->instantiation_args.empty()) {
            homes.bucket_of[name] = shared_bucket_for(decl->instantiation_args.front().get_mangled_name());
        }
    }

    // the entry point is written in the entry file, whatever the table says
    const auto entry_symbol = ctx.options.codegen.entry_symbol();
    if (entry_home && entry_symbol.has_value()) {
        homes.file_of[*entry_symbol] = *entry_home;
    }
}

std::unordered_set<const llvm::GlobalValue *> Compiler::LLVM::reachable_from(
    const std::vector<llvm::GlobalValue *> &roots
)
{
    return reachable_from_impl(roots);
}

std::vector<Compiler::LLVM::UnitPartition> Compiler::LLVM::partition_unit(
    const CmpUnit &unit,
    llvm::Module &module,
    const PartitionEnv &env,
    size_t max_groups,
    bool clone_inline
)
{
    if (!unit.homes.settled) {
        return {};
    }

    const std::unordered_map<const llvm::Function *, uint32_t> home_of = function_homes(unit, module);
    const uint32_t files = static_cast<uint32_t>(unit.homes.files.size());

    // a defined function always has a home; what is left goes to bucket 0
    std::unordered_map<uint32_t, std::vector<llvm::GlobalValue *>> roots_of;
    std::vector<llvm::GlobalValue *> &shared_roots = roots_of[files];

    for (llvm::Function &function : module) {
        if (function.isDeclaration()) {
            continue;
        }

        roots_of[home_of.at(&function)].push_back(&function);
    }

    for (llvm::GlobalVariable &global : module.globals()) {
        if (global.isDeclaration() || global.hasLocalLinkage()) {
            continue;
        }

        // llvm.global_ctors / dtors have to be a root of `__shared` or a
        // lib's `__eco_lib_fini` is extracted into no partition and dlclose
        // never runs it. llvm.used for the same reason: what it keeps is
        // reachable from nothing else, a framework's marker table included.
        // other `llvm.*` metadata stays out
        if (is_llvm_global_name(global.getName())
            && global.getName() != "llvm.global_ctors"
            && global.getName() != "llvm.global_dtors"
            && global.getName() != "llvm.used") {
            continue;
        }

        shared_roots.push_back(&global);
    }

    for (llvm::GlobalAlias &alias : module.aliases()) {
        if (alias.hasLocalLinkage()) {
            continue;
        }

        shared_roots.push_back(&alias);
    }

    std::vector<Group> groups;

    for (uint32_t home = 0; home < files + k_shared_buckets; home++) {
        auto found = roots_of.find(home);
        if (found == roots_of.end() || found->second.empty()) {
            continue;
        }

        const bool shared = home >= files;
        groups.push_back(Group{
            shared ? fmt::format("__shared.{}", home - files) : unit.homes.files[home].filename().string(),
            { home },
            found->second,
            // bucket 0 defines what no function owns: globals, aliases, the ctor lists
            home == files,
        });
    }

    pack_groups(groups, max_groups);

    if (groups.size() < 2) {
        return {};
    }

    std::vector<UnitPartition> partitions;
    partitions.reserve(groups.size());

    GlobalDigests digests;

    for (Group &group : groups) {
        const std::unordered_set<const llvm::GlobalValue *> needed =
            needed_by(group.roots, home_of, group.files, group.shared, clone_inline);
        auto kind = [&](const llvm::GlobalValue *global) {
            return definition_of(global, needed, home_of, group.files, group.shared, clone_inline);
        };

        UnitPartition partition;
        partition.label = group.label;
        partition.shared = group.shared;
        partition.clone_inline = clone_inline;
        partition.files = group.files;
        partition.hex = partition_hex(needed, kind, env, digests);
        partition.weight = group_weight(group);

        for (llvm::GlobalValue *root : group.roots) {
            if (root->hasName()) {
                partition.root_names.push_back(std::string(root->getName()));
            }
        }

        partitions.push_back(std::move(partition));
    }

    return partitions;
}

Compiler::LLVM::PartitionIndex Compiler::LLVM::index_partitions(const CmpUnit &unit, llvm::Module &module)
{
    PartitionIndex index;
    index.home_of = function_homes(unit, module);

    size_t position = 0;
    for (const llvm::GlobalVariable &global : module.globals()) {
        index.position[&global] = position++;
    }
    for (const llvm::Function &function : module) {
        index.position[&function] = position++;
    }
    for (const llvm::GlobalAlias &alias : module.aliases()) {
        index.position[&alias] = position++;
    }
    for (const llvm::GlobalIFunc &ifunc : module.ifuncs()) {
        index.position[&ifunc] = position++;
    }

    return index;
}

std::string Compiler::LLVM::materialize_partition(
    llvm::Module &module,
    const UnitPartition &part,
    const PartitionIndex &index
)
{
    const std::unordered_map<const llvm::Function *, uint32_t> &home_of = index.home_of;

    const std::vector<llvm::GlobalValue *> roots = roots_from_names(module, part.root_names);
    const std::unordered_set<const llvm::GlobalValue *> needed =
        needed_by(roots, home_of, part.files, part.shared, part.clone_inline);

    auto kind = [&](const llvm::GlobalValue *global) {
        return definition_of(global, needed, home_of, part.files, part.shared, part.clone_inline);
    };

    // module order, which is the order CloneModule kept and the object's symbol order follows
    std::vector<const llvm::GlobalValue *> ordered(needed.begin(), needed.end());
    std::sort(ordered.begin(), ordered.end(), [&](const llvm::GlobalValue *left, const llvm::GlobalValue *right) {
        return index.position.at(left) < index.position.at(right);
    });

    llvm::ValueToValueMapTy vmap;
    std::unique_ptr<llvm::Module> clone = clone_needed(
        module, ordered, [&](const llvm::GlobalValue *global) { return kind(global) != Definition::t_declared; }, vmap);

    if (!clone) {
        vmap.clear();
        clone = llvm::CloneModule(module, vmap, [&](const llvm::GlobalValue *global) {
            return kind(global) != Definition::t_declared;
        });
    }

    // an inline copy is a body the inliner may read and the object never holds
    if (part.clone_inline) {
        for (const llvm::GlobalValue *global : ordered) {
            const auto *function = llvm::dyn_cast<llvm::Function>(global);
            if (function == nullptr || kind(function) != Definition::t_inline_copy) {
                continue;
            }

            if (auto *copy = llvm::dyn_cast_or_null<llvm::Function>(vmap.lookup(function))) {
                copy->setComdat(nullptr);
                copy->setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
            }
        }
    }

    keep_odr_from_dce(*clone);
    keep_module_flags_only(*clone);
    drop_unused_declarations(*clone);
    canonicalize_unnamed_locals(*clone);

    if (verify_partitions()) {
        std::string problems;
        llvm::raw_string_ostream stream(problems);
        if (llvm::verifyModule(*clone, &stream)) {
            stream.flush();
            llvm::errs() << "partition " << part.label << " (" << part.hex << ") does not verify:\n" << problems << "\n";
            std::abort();
        }
    }

    return Compiler::LLVM::bitcode_of(*clone);
}
