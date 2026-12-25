import EchoKernel
import EchoKernel.Builder.Sat
import Examples.Induction
import Examples.Corpus

/-
certificates that must not be accepted. each line prints `false`
-/

namespace EchoKernel.Examples.Adversarial
open EchoKernel Induction Std.Tactic.BVDecide

-- 1. a changed statement: the honest certificates, offered for a stronger claim
#eval checkLaws program [] [addZero, addSucc, addTotal, { addComm with claim := same (add (v 0) (v 1)) (v 1) }, addAssoc] proofs

-- 2. a redefined function: `add` now ignores its second argument past zero, so `add_comm` is false
def edited : Program :=
  { program with functions := [{ program.functions[0]! with
      body := some (.match nat (v 0) [v 1, succ (add (.field 0 0 nat) zero)]) }] }
#eval checkLaws edited [] laws proofs

-- 3. a body edit that keeps every law true still invalidates a certificate that names the old body
def reordered : Program :=
  { program with functions := [{ program.functions[0]! with
      body := some (.match nat (v 0) [v 1, add (.field 0 0 nat) (succ (v 1))]) }] }
#eval checkLaws reordered [] laws proofs

-- 4. steps that are not inferences
#eval checkLaws program [] [addZero] [.close (.hyp 0)]
#eval checkLaws program [] [addZero] [.close (.refl (same (add (v 0) zero) (v 0)))]
#eval checkLaws program [] [addZero] [.close (.compute (same (add (v 0) zero) (v 0)) (.bool true) 100)]
#eval checkLaws program [] [addComm] [.close (.lemma 0 [v 0, v 1] [] [])]

-- 5. induction without descent: the "hypothesis" at the same value, by a split on another variable
#eval checkLaws program [] [addComm] [.split 1 [] [[], [10]] [.close (.lemma 0 [] [] []), .close (.lemma 0 [] [] [])]]

-- 6. a fresh name that is not fresh
#eval checkLaws program [] [addZero] [.split 0 [] [[], [0]] [.close (.refl (.bool true)), .close (.refl (.bool true))]]

-- 7. an axiom the module did not declare: count_ones_of_one without ones_u64_of_zero
#eval checkLaws Corpus.Bits.program Corpus.Bits.axioms.tail [Corpus.Bits.countOnesOfOne] [Corpus.Bits.proofs[0]!]

-- 8. a law applied to itself directly
#eval checkLaws program [] [addZero] [.close (.lemma 0 [v 0] [.leaf (v 0)] [])]

-- 9. two values of a datatype with a payload, equal by constructor alone: `succ(zero)` and
-- `succ(succ(zero))` would be. the LRAT certificate is real, for the reading the kernel does not make
def isSucc (t : Term) : Term := .match .bool t [.bool false, .bool true]
def byIndex : Law := { params := [(0, nat), (1, nat)], premises := [isSucc (v 0), isSucc (v 1)], claim := same (v 0) (v 1) }
def byIndexCert : String :=
  let tag (i : Nat) : BVExpr 64 := .var i
  let succTag (i : Nat) : BVLogicalExpr := .ite (.literal (.bin (tag i) .eq (.const 0#64))) (.const false) (.const true)
  let formula := bvImplies (bvRanges program byIndex.params ++ [succTag 0, succTag 1]) (.literal (.bin (tag 0) .eq (tag 1)))
  (Builder.satOracle (.not formula)).getD ""
#eval checkLaws program [] [byIndex]
  [.close (.bvDecide [0, 1] byIndex.claim (.opDefined byIndex.claim [.leaf (v 0), .leaf (v 1)] []) byIndexCert)]

-- 10. a match with an arm missing is not defined for the constructor that has none
def oneArm : Term := .match nat (v 0) [zero]
#eval checkLaws program [] [law [0] (same oneArm oneArm)]
  [.close (.eqRefl .bool nat (.matchDefined nat (v 0) [zero] (.leaf (v 0)) [.ctorDefined 0 0 [] []]))]

-- 11. an answer of a type with no value: `never` has no reading, and every law would hold of each
def never : Program :=
  { datatypes := [{ name := "Never", ctors := [{ name := "more", fields := [.data 0] }] }]
    functions := [{ name := "never", params := [], result := .data 0, body := none }] }
#eval never.checkable
#eval checkLaws never [] [law [] (.bool true)] [.close (.refl (.bool true))]

-- 12. a function that names a parameter twice
#eval { program with functions := [{ name := "twice", params := [(0, .bool), (0, .bool)], result := .bool, body := some (v 0) }] }.checkable

end EchoKernel.Examples.Adversarial
