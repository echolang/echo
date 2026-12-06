import EchoKernel
import Examples.Induction
import Examples.Corpus

/-
certificates that must not be accepted. each line prints `false`
-/

namespace EchoKernel.Examples.Adversarial
open EchoKernel Induction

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

end EchoKernel.Examples.Adversarial
