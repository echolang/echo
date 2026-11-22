import Lake
open System Lake DSL

package echo_kernel where
  -- the builder's SAT solver: CaDiCaL, from the libcadical.a the toolchain ships beside its runtime
  moreLinkArgs := #["-lcadical"]

-- what echoc links and what the soundness theorem covers
@[default_target]
lean_lib EchoKernel

-- untrusted: writes certificates, imported by nothing in EchoKernel
@[default_target]
lean_lib EchoBuilder where
  roots := #[`EchoKernel.Builder.Norm, `EchoKernel.Builder.Sat, `EchoKernel.Builder.Cert,
    `EchoKernel.Builder.Search, `EchoKernel.Builder.Explain]

-- the spike's certificates and the adversarial suite. their `#eval`s reach the solver, so the
-- interpreter needs it natively
lean_lib Examples where
  globs := #[.submodules `Examples]
  precompileModules := true

lean_exe «echo-checker-bench» where
  root := `Bench.Main

lean_exe «arith-bench» where
  root := `Bench.Arith

-- what echoc runs: statement in, verdicts out
lean_exe «echo-checker» where
  root := `Main

-- the builder's half of the solver call, in C
target sat.o pkg : FilePath := do
  let src ← inputTextFile <| pkg.dir / "native" / "sat.c"
  buildLeanO (pkg.buildDir / "native" / "sat.o") src

extern_lib libechosat pkg := do
  let name := nameToStaticLib "echosat"
  let obj ← sat.o.fetch
  buildStaticLib (pkg.staticLibDir / name) #[obj]
