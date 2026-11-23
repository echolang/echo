import EchoKernel.Builder.Norm
import Std.Data.HashMap

/-
LRAT certificates from CaDiCaL, the solver Lean ships, linked in. untrusted: the kernel bit-blasts the
formula again and checks the certificate against that, so a wrong proof here is a refused step
-/

namespace EchoKernel.Builder
open Std.Tactic.BVDecide

-- native/sat.c: the solver linked into this binary. true when it refuted the clauses, the LRAT proof
-- then in the file named
@[extern "echo_sat_lrat"]
opaque satLrat (clauses : @& ByteArray) (proof : @& String) (conflicts : UInt32) : IO Bool

-- little-endian int32 literals, a 0 ending each clause, in the order and numbering `CNF.dimacs` writes:
-- LRAT names an input clause by its position
def satClauses (cnf : Std.Sat.CNF Nat) : ByteArray := Id.run do
  let push (out : ByteArray) (lit : UInt32) : ByteArray :=
    out.push lit.toUInt8 |>.push (lit >>> 8).toUInt8 |>.push (lit >>> 16).toUInt8 |>.push (lit >>> 24).toUInt8
  let mut out := ByteArray.empty
  for clause in cnf.clauses do
    for lit in clause do
      let n := (lit.1 + 1).toUInt32
      out := push out (if lit.2 then n else 0 - n)
    out := push out 0
  return out

-- the search asks the same question from many branches, so each formula is solved once per process.
-- keyed by its hash: a collision hands back a certificate the checker refuses, never a verdict
initialize satAnswers : IO.Ref (Std.HashMap UInt64 (Option String)) ← IO.mkRef {}

-- a formula CaDiCaL cannot refute within a million conflicts gets no certificate: the law is not proven,
-- and the same on every machine, which a time limit would not be
def satCertificate (bv : BVLogicalExpr) : IO (Option String) := do
  if let some known := (← satAnswers.get)[hash bv]? then return known
  let cnf := Std.Sat.AIG.toCNF bv.bitblast.relabelNat
  let dir ← IO.FS.createTempDir
  let proof := dir / "proof.lrat"
  let refuted ← satLrat (satClauses cnf) proof.toString 1000000
  let cert ← if refuted then some <$> IO.FS.readFile proof else pure none
  IO.FS.removeDirAll dir
  satAnswers.modify (·.insert (hash bv) cert)
  pure cert

unsafe def satOracleImpl (bv : BVLogicalExpr) : Option String :=
  match unsafeBaseIO (satCertificate bv |>.toBaseIO) with
  | .ok cert => cert
  | .error _ => none

@[implemented_by satOracleImpl]
opaque satOracle : BVLogicalExpr → Option String

end EchoKernel.Builder
