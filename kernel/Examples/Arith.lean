import EchoKernel
import EchoKernel.Builder.Sat

/-
laws that need arithmetic, through the bit-vector rule: certificates from CaDiCaL, checked by Std's
verified LRAT checker inside the kernel
-/

namespace EchoKernel.Examples.Arith
open EchoKernel EchoKernel.Builder

def int16 : Ty := .int 16 true
def int32 : Ty := .int 32 true
def int64 : Ty := .int 64 true
def uint32 : Ty := .int 32 false
def uint64 : Ty := .int 64 false
def eqT (ty : Ty) (a b : Term) : Term := .bin .eq .bool ty a b
def ltT (ty : Ty) (a b : Term) : Term := .bin .lt .bool ty a b
def notT (a : Term) : Term := .un .not .bool .bool a
def bin (op : Op) (ty : Ty) (a b : Term) : Term := .bin op ty ty a b

def kitFor (P : Program) (law : Law) (hyps : List Atom := law.premises.map Atom.truth) : Kit :=
  hyps.zipIdx.foldl (fun K (h, i) => K.hyp i h) { P, vars := law.params, oracle := satOracle }

def closeLaw (P : Program) (law : Law) : Proof :=
  .close ((kitFor P law).prove law.claim |>.getD (.refl (.bool false)))

/- tests_eco/laws/ring_identities: integer `+ - *` wrap, so the ring identities hold at every width -/
namespace Ring
def P : Program := { datatypes := [], functions := [] }
def v (i : Nat) (ty : Ty) := Term.var i ty
def law (ty : Ty) (n : Nat) (claim : Term) (premises : List Term := []) : Law :=
  { params := (List.range n).map (·, ty), premises, claim }

def laws : List (String × Law) := [
  ("add_comm", law int32 2 (eqT int32 (bin .add int32 (v 0 int32) (v 1 int32)) (bin .add int32 (v 1 int32) (v 0 int32)))),
  ("add_assoc", law int64 3 (eqT int64 (bin .add int64 (bin .add int64 (v 0 int64) (v 1 int64)) (v 2 int64))
    (bin .add int64 (v 0 int64) (bin .add int64 (v 1 int64) (v 2 int64))))),
  ("neg_is_sub", law int32 1 (eqT int32 (.un .neg int32 int32 (v 0 int32)) (bin .sub int32 (.int int32 0) (v 0 int32)))),
  ("double_is_twice", law uint32 1 (eqT uint32 (bin .add uint32 (v 0 uint32) (v 0 uint32))
    (bin .mul uint32 (v 0 uint32) (.int uint32 2)))),
  ("next_after_sum", law int32 2 (eqT int32 (bin .add int32 (v 0 int32) (bin .add int32 (v 1 int32) (.int int32 1))) (.int int32 6))
    [eqT int32 (bin .add int32 (v 0 int32) (v 1 int32)) (.int int32 5)]),
  ("next_after_wrap", law int32 2 (eqT int32 (bin .add int32 (bin .add int32 (v 0 int32) (v 1 int32)) (.int int32 1)) (.int int32 0))
    [eqT int32 (bin .add int32 (v 0 int32) (v 1 int32)) (.int int32 (2 ^ 32 - 1))]),
  ("not_not", law int32 1 (eqT int32 (.un .bitNot int32 int32 (.un .bitNot int32 int32 (v 0 int32))) (v 0 int32))),
  ("and_zero", law int32 1 (eqT int32 (bin .bitAnd int32 (v 0 int32) (.int int32 0)) (.int int32 0))),
  ("or_zero", law int32 1 (eqT int32 (bin .bitOr int32 (v 0 int32) (.int int32 0)) (v 0 int32))),
  ("xor_self", law int32 1 (eqT int32 (bin .bitXor int32 (v 0 int32) (v 0 int32)) (.int int32 0))),
  ("square_of_sum", law int16 2 (eqT int16
    (bin .mul int16 (bin .add int16 (v 0 int16) (v 1 int16)) (bin .add int16 (v 0 int16) (v 1 int16)))
    (bin .add int16 (bin .add int16 (bin .mul int16 (v 0 int16) (v 0 int16))
      (bin .mul int16 (bin .mul int16 (.int int16 2) (v 0 int16)) (v 1 int16)))
      (bin .mul int16 (v 1 int16) (v 1 int16))))),
  ("mul_distributes", law uint64 3 (eqT uint64
    (bin .mul uint64 (v 0 uint64) (bin .add uint64 (v 1 uint64) (v 2 uint64)))
    (bin .add uint64 (bin .mul uint64 (v 0 uint64) (v 1 uint64)) (bin .mul uint64 (v 0 uint64) (v 2 uint64)))))]
end Ring

/- tests_eco/laws/axiom_applied
#[echoc::intrinsic: "llvm.smin"] function smallest(int32 $a, int32 $b) : int32;
#[echoc::axiom] law smallest_picks_b(int32 $a, int32 $b) given $b < $a : smallest($a, $b) == $b;
#[echoc::axiom] law smallest_picks_a(int32 $a, int32 $b) given !($b < $a) : smallest($a, $b) == $a;
law smallest_commutes(int32 $a, int32 $b) : smallest($a, $b) == smallest($b, $a)
{ if ($b < $a) { ... } else if ($a < $b) { ... } else { ... } } -/
namespace Smallest
def P : Program where
  datatypes := []
  functions := [
    { name := "smallest", params := [(0, int32), (1, int32)], result := int32, body := none }]
def a := Term.var 0 int32
def b := Term.var 1 int32
def smallest (x y : Term) := Term.app 0 int32 [x, y]
def axioms : List Law := [
  { params := [(0, int32), (1, int32)], premises := [ltT int32 b a], claim := eqT int32 (smallest a b) b },
  { params := [(0, int32), (1, int32)], premises := [notT (ltT int32 b a)], claim := eqT int32 (smallest a b) a }]
def commutes : Law :=
  { params := [(0, int32), (1, int32)], premises := [], claim := eqT int32 (smallest a b) (smallest b a) }

-- an axiom at arguments, its premise shown by the kit
def apply (K : Kit) (k : Nat) (x y : Term) : Kit :=
  let L := axioms[k]!.sequent
  let prem := match L.hyps with
    | [.same p _] => p.subst (substOfList [0, 1] [x, y])
    | _ => .bool false
  K.useLemma k L [x, y] [K.prove prem |>.getD (.refl (.bool false))]

def proof : Proof :=
  let ba := ltT int32 b a
  let ab := ltT int32 a b
  let hyps (hs : List Atom) := kitFor P commutes hs
  let close (K : Kit) := Proof.close (K.prove commutes.claim |>.getD (.refl (.bool false)))
  let defined (t : Term) := (hyps []).defined? t |>.getD (.refl (.bool false))
  .boolCases ba (defined ba)
    (close (apply (apply (hyps [Atom.truth ba]) 0 a b) 1 b a))
    (.boolCases ab (defined ab)
      (close (apply (apply (hyps [.same ba (.bool false), Atom.truth ab]) 1 a b) 0 b a))
      -- the last branch: the two false tests as truths the bit-vector rule can use, then the axioms
      (let hs := [Atom.same ba (.bool false), .same ab (.bool false)]
       let K := hyps hs
       .cut (Atom.truth (notT ba)) (K.prove (notT ba) |>.getD (.refl (.bool false)))
         (.cut (Atom.truth (notT ab)) (K.prove (notT ab) |>.getD (.refl (.bool false)))
           (close (apply (apply (hyps (hs ++ [Atom.truth (notT ba), Atom.truth (notT ab)])) 1 a b) 1 b a)))))
end Smallest

/- tests_eco/laws/recursive_definedness
enum nat { case zero; indirect case succ(nat $pred); }
function shares(nat $n, int32 $d) : int32 { match ($n) { .zero => 0, .succ($p) => 100 / $d + shares($p, $d) } }
law shares_defined(nat $n, int32 $d) given $d > 0 : shares($n, $d) == shares($n, $d) -/
namespace Shares
def nat : Ty := .data 0
def P : Program where
  datatypes := [{ name := "nat", ctors := [{ name := "zero", fields := [] }, { name := "succ", fields := [nat] }] }]
  functions := [
    { name := "shares", params := [(0, nat), (1, int32)], result := int32,
      body := some (.match int32 (.var 0 nat) [.int int32 0,
        bin .add int32 (bin .div int32 (.int int32 100) (.var 1 int32))
          (.app 0 int32 [.field 0 0 nat, .var 1 int32])]) }]
def n := Term.var 0 nat
def d := Term.var 1 int32
def shares (x y : Term) := Term.app 0 int32 [x, y]
def law : Law where
  params := [(0, nat), (1, int32)]
  premises := [ltT int32 (.int int32 0) d]
  claim := eqT int32 (shares n d) (shares n d)

def proof : Proof :=
  let caseKit (vars : List (Nat × Ty)) : Kit :=
    Kit.hyp { P := P, vars := vars, oracle := satOracle } 0 (Atom.truth (ltT int32 (.int int32 0) d))
  let claimAt (t : Term) := law.claim.subst (single 0 t)
  let ih := Sequent.subst (single 0 (.var 10 nat)) law.sequent []
  .split 0 [] [[], [10]] [
    .close ((caseKit [(1, int32)]).prove (claimAt (.ctor 0 0 [])) |>.getD (.refl (.bool false))),
    .close (((caseKit [(1, int32), (10, nat)]).useLemma 0 ih [] [.hyp 0]).prove (claimAt (.ctor 0 1 [.var 10 nat]))
      |>.getD (.refl (.bool false)))]
end Shares

end EchoKernel.Examples.Arith
