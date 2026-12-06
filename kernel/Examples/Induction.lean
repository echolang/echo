import EchoKernel
import EchoKernel.Builder.Norm

/-
tests_eco/laws/induction, as echoc's translator and an untrusted builder would hand it over

enum Nat { case zero; indirect case succ(Nat $pred); }
function add(const Nat& $a, const Nat& $b) : Nat
  match ($a) { Nat::zero => $b, Nat::succ($p) => Nat::succ(add($p, $b)) }

`add_total` is new: the strict semantics makes termination something a proof shows, and a builder
that sees structural recursion can always write this lemma
-/

namespace EchoKernel.Examples.Induction
open EchoKernel EchoKernel.Builder

def nat : Ty := .data 0
def zero : Term := .ctor 0 0 []
def succ (t : Term) : Term := .ctor 0 1 [t]
def add (a b : Term) : Term := .app 0 nat [a, b]
def same (a b : Term) : Term := .bin .eq .bool nat a b
def v (i : Nat) : Term := .var i nat

def program : Program where
  datatypes := [{ name := "Nat", ctors := [{ name := "zero", fields := [] }, { name := "succ", fields := [nat] }] }]
  functions := [{
    name := "add", params := [(0, nat), (1, nat)], result := nat,
    body := some (.match nat (v 0) [v 1, succ (add (.field 0 0 nat) (v 1))]) }]

def law (params : List Nat) (claim : Term) : Law :=
  { params := params.map (·, nat), premises := [], claim := claim }

def addZero := law [0] (same (add (v 0) zero) (v 0))
def addSucc := law [0, 1] (same (add (v 0) (succ (v 1))) (succ (add (v 0) (v 1))))
def addTotal := law [0, 1] (same (add (v 0) (v 1)) (add (v 0) (v 1)))
def addComm := law [0, 1] (same (add (v 0) (v 1)) (add (v 1) (v 0)))
def addAssoc := law [0, 1, 2] (same (add (add (v 0) (v 1)) (v 2)) (add (v 0) (add (v 1) (v 2))))

def laws : List Law := [addZero, addSucc, addTotal, addComm, addAssoc]

def kit : Kit := { P := program }

/-
the proof of law `k` by induction on $a (variable 0), its successor field named 10. `steps` gets
the case's kit, the claim instantiated for the case, and the index of the induction hypothesis
-/
def induct (k : Nat) (body : Bool → Kit → Kit) : Proof :=
  let L := laws[k]!
  let claimAt (t : Term) := L.claim.subst (single 0 t)
  let ih := Sequent.subst (single 0 (v 10)) L.sequent []
  .split 0 [] [[], [10]] [
    .close ((body false kit).prove (claimAt zero) |>.getD (.refl (.bool false))),
    .close ((body true (kit.useLemma k ih [])).prove (claimAt (succ (v 10))) |>.getD (.refl (.bool false)))
  ]

def known (k : Nat) : Sequent := laws[k]!.sequent

def proofs : List Proof := [
  induct 0 fun _ K => K,
  induct 1 fun _ K => K,
  induct 2 fun _ K => K,
  induct 3 fun
    | false, K => K.useLemma 0 (known 0) [v 1]
    | true, K => K.useLemma 1 (known 1) [v 1, v 10],
  induct 4 fun
    | false, K => K.useLemma 2 (known 2) [v 1, v 2]
    | true, K => (K.useLemma 2 (known 2) [v 10, v 1]).useLemma 2 (known 2) [v 1, v 2]
]

#eval checkLaws program [] laws proofs

-- the same certificates, offered for laws they do not prove
#eval checkLaws program [] [addZero, addSucc, addTotal, { addComm with claim := same (add (v 0) (v 1)) (v 0) }, addAssoc] proofs
#eval checkLaws program [] [addZero, addSucc, addTotal, addComm, { addAssoc with params := addAssoc.params.take 2 }] proofs

end EchoKernel.Examples.Induction
