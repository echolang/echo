import EchoKernel
import EchoKernel.Builder.Sat

/-
more of tests_eco/laws and the stdlib, as echoc would hand them over: the statement from the
translator, the certificate from the untrusted builder
-/

namespace EchoKernel.Examples.Corpus
open EchoKernel EchoKernel.Builder

def int32 : Ty := .int 32 true
def uint32 : Ty := .int 32 false
def uint64 : Ty := .int 64 false
def eqT (ty : Ty) (a b : Term) : Term := .bin .eq .bool ty a b
def notT (a : Term) : Term := .un .not .bool .bool a

-- a law whose premises the kit learns, closed by normalizing the claim
def closeWith (K : Kit) (law : Law) (setup : Kit → Kit := id) : Proof :=
  let K := (law.premises.zipIdx.foldl (fun K (p, i) => K.hyp i (Atom.truth p)) K)
  .close ((setup K).prove law.claim |>.getD (.refl (.bool false)))

/- tests_eco/laws/payload_enum_split
enum plain { case ok; case error(int32 $e);
  const function has_value() : bool { match ($this) { ok => true, error($e) => false } }
  const function failed() : bool { match ($this) { ok => false, error($e) => true } } } -/
namespace Payload
def plain : Ty := .data 0
def program : Program where
  datatypes := [{ name := "plain", ctors := [{ name := "ok", fields := [] }, { name := "error", fields := [int32] }] }]
  functions := [
    { name := "has_value", params := [(0, plain)], result := .bool,
      body := some (.match .bool (.var 0 plain) [.bool true, .bool false]) },
    { name := "failed", params := [(0, plain)], result := .bool,
      body := some (.match .bool (.var 0 plain) [.bool false, .bool true]) }]
def hv (t : Term) : Term := .app 0 .bool [t]
def fl (t : Term) : Term := .app 1 .bool [t]
def s : Term := .var 0 plain

def laws : List Law := [
  { params := [(0, plain)], premises := [], claim := notT (eqT .bool (hv s) (fl s)) },
  { params := [(0, plain)], premises := [], claim := eqT .bool (hv s) (notT (fl s)) }]

-- one level of a type that does not hold itself: split, then evaluate
def bySplit (law : Law) : Proof :=
  let K : Kit := { P := program }
  .split 0 [] [[], [10]] [
    .close (K.prove (law.claim.subst (single 0 (.ctor 0 0 []))) |>.getD (.refl (.bool false))),
    .close (K.prove (law.claim.subst (single 0 (.ctor 0 1 [.var 10 int32]))) |>.getD (.refl (.bool false)))]

#eval checkLaws program [] laws (laws.map bySplit)
end Payload

/- tests_eco/laws/partial_operators, the two laws whose definedness is a premise
function per(int32 $a, int32 $b) : int32 { return $a / $b; } -/
namespace Partial
def program : Program where
  datatypes := []
  functions := [
    { name := "per", params := [(0, int32), (1, int32)], result := int32,
      body := some (.bin .div int32 int32 (.var 0 int32) (.var 1 int32)) }]
def a := Term.var 0 int32
def b := Term.var 1 int32

-- law quotient(int32 $a, int32 $b) given $b != 0, $b != -1 : per($a, $b) == $a / $b;
def quotient : Law :=
  { params := [(0, int32), (1, int32)], premises := [notEq int32 b 0, notEq int32 b (2 ^ 32 - 1)],
    claim := eqT int32 (.app 0 int32 [a, b]) (.bin .div int32 int32 a b) }

-- law shifted_by_a_premise(uint32 $x, uint32 $k) given $k < 32 : ($x >> $k) == ($x >> $k);
def shifted : Law :=
  let x := Term.var 0 uint32
  let k := Term.var 1 uint32
  { params := [(0, uint32), (1, uint32)], premises := [.bin .lt .bool uint32 k (.int uint32 32)],
    claim := eqT uint32 (.bin .shr uint32 uint32 x k) (.bin .shr uint32 uint32 x k) }

-- the guard of a signed `/` is bit-blasted
def K : Kit := { P := program, vars := [(0, int32), (1, int32)], oracle := satOracle }
#eval checkLaws program [] [quotient, shifted] [closeWith K quotient, closeWith K shifted]

-- without its premises neither is provable, and the kernel will not take the same certificate
#eval checkLaws program [] [{ quotient with premises := [notEq int32 b 0] }] [closeWith K quotient]
#eval checkLaws program [] [{ shifted with premises := [] }] [closeWith K shifted]
end Partial

/- stdlib/core/bits.eco and stdlib/tests/core/bits.eco: an intrinsic only axioms describe
#[echoc::axiom] law ones_u64_of_zero(uint64 $x) given $x == 0 : count_ones($x) == 0;
#[echoc::axiom] law ones_u64_step(uint64 $x) : count_ones($x) == ($x & 1) + count_ones($x >> 1);
#[echoc::axiom] law cttz_u64_of_odd(uint64 $x) given ($x & 1) == 1 : cttz_u64($x, false) == 0;
#[echoc::axiom] law cttz_u64_step(uint64 $x) given $x != 0, ($x & 1) == 0 : cttz_u64($x, false) == 1 + cttz_u64($x >> 1, false); -/
namespace Bits
def program : Program where
  datatypes := []
  functions := [
    { name := "count_ones", params := [(0, uint64)], result := uint64, body := none },
    { name := "cttz_u64", params := [(0, uint64), (1, .bool)], result := uint64, body := none }]
def x := Term.var 0 uint64
def lit (n : Nat) := Term.int uint64 n
def ones (t : Term) := Term.app 0 uint64 [t]
def cttz (t : Term) := Term.app 1 uint64 [t, .bool false]
def andT (a b : Term) := Term.bin .bitAnd uint64 uint64 a b
def shr1 (t : Term) := Term.bin .shr uint64 uint64 t (lit 1)
def plus (a b : Term) := Term.bin .add uint64 uint64 a b

def axioms : List Law := [
  { params := [(0, uint64)], premises := [eqT uint64 x (lit 0)], claim := eqT uint64 (ones x) (lit 0) },
  { params := [(0, uint64)], premises := [], claim := eqT uint64 (ones x) (plus (andT x (lit 1)) (ones (shr1 x))) },
  { params := [(0, uint64)], premises := [eqT uint64 (andT x (lit 1)) (lit 1)], claim := eqT uint64 (cttz x) (lit 0) },
  { params := [(0, uint64)], premises := [notEq uint64 x 0, eqT uint64 (andT x (lit 1)) (lit 0)],
    claim := eqT uint64 (cttz x) (plus (lit 1) (cttz (shr1 x))) }]

-- law count_ones_of_one() : bits::count_ones(1 as uint64) == 1
def countOnesOfOne : Law := { params := [], premises := [], claim := eqT uint64 (ones (lit 1)) (lit 1) }
-- law trailing_zeros_of_eight() : bits::trailing_zeros(8 as uint64) == 3
def trailingOfEight : Law := { params := [], premises := [], claim := eqT uint64 (cttz (lit 8)) (lit 3) }

def K : Kit := { P := program }
def ax (k : Nat) : Sequent := axioms[k]!.sequent
-- an axiom's premises at constants evaluate
def at_ (K : Kit) (k : Nat) (n : Nat) : Kit :=
  let L := ax k
  let σ := substOfList (namesOf L.vars) [lit n]
  let prems := L.hyps.map fun h =>
    match h with
    | .same p _ => Deriv.compute (p.subst σ) (.bool true) 100
    | _ => .refl (.bool false)
  K.useLemma k L [lit n] prems

def proofs : List Proof := [
  closeWith K countOnesOfOne (fun K => at_ (at_ K 1 1) 0 0),
  closeWith K trailingOfEight (fun K => at_ (at_ (at_ (at_ K 3 8) 3 4) 3 2) 2 1)]

#eval checkLaws program axioms [countOnesOfOne, trailingOfEight] proofs
-- the same steps do not prove a different count
#eval checkLaws program axioms [{ countOnesOfOne with claim := eqT uint64 (ones (lit 1)) (lit 2) }, trailingOfEight] proofs
end Bits

end EchoKernel.Examples.Corpus
