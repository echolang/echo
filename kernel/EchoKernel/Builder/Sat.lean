import EchoKernel.Builder.Norm
import Std.Data.HashMap

/-
LRAT certificates from CaDiCaL, the solver Lean ships, linked in. untrusted: the kernel bit-blasts the
formula again and checks the certificate against that, so a wrong proof here is a refused step
-/

namespace EchoKernel.Builder
open Std.Tactic.BVDecide

-- native/sat.c: the solver linked into this binary. in the low byte 1 when it refuted the clauses, 2 when
-- the search it was for was abandoned first, 3 when they can hold, else 0; above it the clauses it
-- learned, one a conflict. then its LRAT proof, cut down to the steps the end of it rests on, or where they
-- can hold a `1` or a `0` for each variable
@[extern "echo_sat_lrat"]
opaque satLrat (clauses : @& ByteArray) (conflicts : UInt32) (epoch : UInt64) : IO (UInt64 × String)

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

-- the search asks the same question from many branches, and a second go at it asks what the first did, so
-- each formula is solved once per law or lemma: its certificate, or none and the conflicts it was given,
-- none of those for one that can hold. keyed by its hash: a collision hands back a certificate the
-- checker refuses, never a verdict
initialize satAnswers : IO.Ref (Std.HashMap UInt64 (Option String × Option Nat)) ← IO.mkRef {}

-- values that made formulas hold, the newest first, each by the hash of what it is a value of
initialize satModels : IO.Ref (List (Std.HashMap UInt64 Nat)) ← IO.mkRef []

-- what one law's searches solved, forgotten before the next
def clearSatAnswers : IO Unit := do
  satAnswers.set {}
  satModels.set []

-- how many values are kept, and tried before the solver
def k_models : Nat := 8

-- a variable's hash: the term it stands for, else the variable itself
def nameOf (names : List (Nat × UInt64)) (i : Nat) : UInt64 := (names.lookup i).getD (mixHash 0x5a7 (hash i))

-- the values the solver gave each input bit, by the hash of the variable the bit is of
def modelOf (names : List (Nat × UInt64)) (entry : Std.Sat.AIG.Entrypoint BVBit) (bits : String) : Std.HashMap UInt64 Nat :=
  let bits := bits.toUTF8
  entry.aig.decls.size.fold (init := {}) fun i _ model =>
    match entry.aig.decls[i] with
    | .atom b => if bits[i]? == some 49 then
        model.alter (nameOf names b.var) fun was => some (was.getD 0 ||| (1 <<< b.idx.val)) else model
    | _ => model

-- a formula's value where each variable has one, a part met again read once
abbrev Values := StateM (Std.HashMap UInt64 Nat)

partial def bitsAt (value : Nat → Nat) {w : Nat} (e : BVExpr w) : Values (BitVec w) := do
  if let some v := (← get)[hash e]? then return BitVec.ofNat w v
  let v ← fresh e
  modify (·.insert (hash e) v.toNat)
  return v
where
  fresh : {w : Nat} → BVExpr w → Values (BitVec w)
    | w, .var i => return BitVec.ofNat w (value i)
    | _, .const v => return v
    | _, .extract start len a => return (← bitsAt value a).extractLsb' start len
    | _, .bin a op b => return op.eval (← bitsAt value a) (← bitsAt value b)
    | _, .un op a => return op.eval (← bitsAt value a)
    | _, .append a b h => return h ▸ ((← bitsAt value a) ++ (← bitsAt value b))
    | _, .replicate n a h => return h ▸ (← bitsAt value a).replicate n
    | _, .shiftLeft a b => return (← bitsAt value a) <<< (← bitsAt value b)
    | _, .shiftRight a b => return (← bitsAt value a) >>> (← bitsAt value b)
    | _, .arithShiftRight a b => return (← bitsAt value a).sshiftRight' (← bitsAt value b)

partial def truthAt (value : Nat → Nat) : BVLogicalExpr → Values Bool
  | .literal (.bin a op b) => return op.eval (← bitsAt value a) (← bitsAt value b)
  | .literal (.getLsbD a i) => return (← bitsAt value a).getLsbD i
  | .const b => return b
  | .not a => return !(← truthAt value a)
  | .gate op a b => return op.eval (← truthAt value a) (← truthAt value b)
  | .ite a b c => do if ← truthAt value a then truthAt value b else truthAt value c

-- whether `bv` holds at values kept before: it can hold, and the solver has nothing to refute
def holdsAt (names : List (Nat × UInt64)) (bv : BVLogicalExpr) (model : Std.HashMap UInt64 Nat) : Bool :=
  (truthAt (fun i => (model[nameOf names i]?).getD 0) bv).run' {}

-- clauses built per step of the law's count
def k_clauses_per_step : Nat := 16

-- the steps one conflict of the solver costs: a conflict is work like the rest of the search, and a
-- formula it cannot refute would otherwise cost time no count bounds
def k_steps_per_conflict : Nat := 4

-- the most conflicts one formula may take
def k_conflicts : Nat := 1000000

-- a formula CaDiCaL cannot refute within the conflicts the law's steps leave, a million at most, gets
-- no certificate: the law is not proven, and the same on every machine, which a time limit would not
-- be. building the clauses and every conflict are work the law's steps pay for, and past them there
-- is no answer, nor one recorded
def satCertificate (names : List (Nat × UInt64)) (bv : BVLogicalExpr) : IO (Option String) := do
  let key := hash bv
  let before := (← satAnswers.get)[key]?
  match before with
  | some (some cert, _) => return some cert
  | some (none, none) => return none
  | _ => pure ()
  let began ← IO.monoNanosNow
  if !(← takeSteps 1) then return none
  let models ← satModels.get
  if let some k := models.findIdx? (holdsAt names bv) then
    satModels.set ((models[k]?).toList ++ models.eraseIdx k)
    satAnswers.modify (·.insert key (none, none))
    noteSolver false true ((← IO.monoNanosNow) - began)
    return none
  let entry := bv.bitblast
  let cnf := Std.Sat.AIG.toCNF entry.relabelNat
  if !(← takeSteps (cnf.clauses.size / k_clauses_per_step + 1)) then return none
  let conflicts := min k_conflicts ((← stepsLeft) / k_steps_per_conflict)
  if conflicts == 0 then return none
  -- one not refuted within as many conflicts before is not now
  if let some (none, some tried) := before then
    if conflicts ≤ tried then return none
  let (word, proof) ← satLrat (satClauses cnf) conflicts.toUInt32 (← stepEpoch).toUInt64
  let answer := word &&& 0xff
  let _ ← takeSteps ((word >>> 8).toNat * k_steps_per_conflict)
  let cert := if answer == 1 then some proof else none
  -- an abandoned search's answer says nothing about the formula
  if answer != 2 then satAnswers.modify (·.insert key (cert, if answer == 0 then some conflicts else none))
  if answer == 3 then satModels.modify fun kept => (modelOf names entry proof :: kept).take k_models
  noteSolver (answer == 1) false ((← IO.monoNanosNow) - began)
  return cert

unsafe def satOracleImpl (names : List (Nat × UInt64)) (bv : BVLogicalExpr) : Option String :=
  match unsafeBaseIO (satCertificate names bv |>.toBaseIO) with
  | .ok cert => cert
  | .error _ => none

@[implemented_by satOracleImpl]
opaque satOracle : List (Nat × UInt64) → BVLogicalExpr → Option String

end EchoKernel.Builder
