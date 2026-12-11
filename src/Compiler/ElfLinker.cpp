#include "Compiler/ElfLinker.h"

#include "Compiler/CodegenTarget.h"
#include "Compiler/HostTool.h"

#include <llvm/Support/raw_ostream.h>

#if defined(ECO_HAVE_LLD)
#include <lld/Common/Driver.h>

LLD_HAS_DRIVER(elf)
#endif

#include <vector>

bool Compiler::has_elf_linker()
{
#if defined(ECO_HAVE_LLD)
    return true;
#else
    return false;
#endif
}

int Compiler::run_elf_linker(int argc, char **argv)
{
#if defined(ECO_HAVE_LLD)
    // lld picks its flavor off argv[0], and a C driver spawned us under echoc's own path
    std::vector<const char *> args = { "ld.lld" };

    for (int i = 1; i < argc; ++i) {
        args.push_back(argv[i]);
    }

    const lld::Result result = lld::lldMain(args, llvm::outs(), llvm::errs(), { { lld::Gnu, &lld::elf::link } });
    return result.retCode;
#else
    (void)argc;
    (void)argv;
    llvm::errs() << "this echoc was built without lld (-DECO_LLD=ON), so it cannot link ELF\n";
    return 1;
#endif
}

void Compiler::append_elf_linker_args(std::vector<std::string> &argv, const CodegenTarget &row)
{
    if (!row.links_with_echoc_lld()) {
        return;
    }

    argv.push_back("-fuse-ld=lld");
    argv.push_back("--ld-path=" + process_executable().string());
}

std::vector<std::pair<std::string, std::string>> Compiler::elf_linker_environment()
{
    return { { k_elf_linker_env, "1" } };
}

std::vector<std::pair<std::string, std::string>> Compiler::link_environment(const CodegenTarget &row)
{
    if (!row.links_with_echoc_lld()) {
        return {};
    }

    return elf_linker_environment();
}
