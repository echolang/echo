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
  -- laws its proof may use and nothing else may: what a generic law takes of its type parameters'
  -- constraints, each as a law of its own over its own parameters
  assumes : List (List (Nat × Ty) × List Term × Term) := []
  deriving Repr, Inhabited

def Law.Holds (P : Program) (I : Interp) (law : Law) : Prop :=
  ∀ ρ : Env, Env.wellSorted P ρ law.params →
    (∀ p ∈ law.premises, Truth P I ρ p) → Truth P I ρ law.claim

def Law.assumptions (law : Law) : List Law :=
  law.assumes.map fun (params, premises, claim) => { params, premises, claim }

-- a law with assumptions holds wherever they do
def Law.HoldsAssuming (P : Program) (I : Interp) (law : Law) : Prop :=
  (∀ a ∈ law.assumptions, a.Holds P I) → law.Holds P I

-- the program's axioms are hypotheses: a law holds under every reading of the opaque functions they
-- allow
def Law.HoldsUnder (P : Program) (axioms : List Law) (law : Law) : Prop :=
  ∀ I : Interp, (∀ a ∈ axioms, a.Holds P I) → law.Holds P I

end EchoKernel
