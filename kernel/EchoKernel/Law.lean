import EchoKernel.Core.Semantics

/-
what a law means. it holds when, wherever every premise evaluates to true, the claim evaluates to
true: a claim that is undefined there does not hold. definedness is part of what a proof proves
-/

namespace EchoKernel

-- one law as echoc's translator hands it over
structure Law where
  params : List (Nat × Ty)
  premises : List Term
  claim : Term
  deriving Repr, Inhabited

def Law.Holds (P : Program) (I : Interp) (law : Law) : Prop :=
  ∀ ρ : Env, Env.wellSorted P ρ law.params →
    (∀ p ∈ law.premises, Truth P I ρ p) → Truth P I ρ law.claim

-- the program's axioms are hypotheses: a law holds under every reading of the opaque functions they
-- allow
def Law.HoldsUnder (P : Program) (axioms : List Law) (law : Law) : Prop :=
  ∀ I : Interp, (∀ a ∈ axioms, a.Holds P I) → law.Holds P I

end EchoKernel
