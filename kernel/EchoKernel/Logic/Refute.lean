import EchoKernel.Core.Interpreter
import EchoKernel.Core.Deterministic
import EchoKernel.Law

/-
the other two answers about a law, each from one assignment of its parameters. a counterexample
makes the premises true and the claim false, so the law fails under every reading of the opaque
functions. a witness makes the premises true, so the law is not vacuous. both run the evaluator, and
both give up on an opaque call, a claim with no value or a run out of fuel
-/

namespace EchoKernel

def Law.envOf (law : Law) (vals : List Value) : Env := Env.bind (law.params.map (·.1)) vals

def Law.sortedAt (P : Program) (law : Law) (ρ : Env) : Bool :=
  law.params.all fun v => Value.hasTy P (ρ v.1) v.2

def Law.premisesTrue (P : Program) (fuel : Nat) (law : Law) (ρ : Env) : Bool :=
  law.premises.all fun p => decide (evalTerm P fuel ρ [] p = some (.bool true))

def refutes (P : Program) (fuel : Nat) (law : Law) (vals : List Value) : Bool :=
  let ρ := law.envOf vals
  law.sortedAt P ρ && law.premisesTrue P fuel ρ && decide (evalTerm P fuel ρ [] law.claim = some (.bool false))

def witnesses (P : Program) (fuel : Nat) (law : Law) (vals : List Value) : Bool :=
  let ρ := law.envOf vals
  law.sortedAt P ρ && law.premisesTrue P fuel ρ

theorem Law.sorted_of {P : Program} {law : Law} {ρ : Env} (h : law.sortedAt P ρ = true) :
    Env.wellSorted P ρ law.params := by
  intro v hv
  exact List.all_eq_true.mp h v hv

theorem Law.premises_of {P : Program} {I : Interp} {fuel : Nat} {law : Law} {ρ : Env}
    (h : law.premisesTrue P fuel ρ = true) : ∀ p ∈ law.premises, Truth P I ρ p := by
  intro p hp
  exact evalTerm_sound I fuel ρ [] p _ (of_decide_eq_true (List.all_eq_true.mp h p hp))

-- a refuted law holds under no reading of the opaque functions
theorem refutes_sound {P : Program} {fuel : Nat} {law : Law} {vals : List Value}
    (h : refutes P fuel law vals = true) (I : Interp) : ¬ law.Holds P I := by
  simp only [refutes, Bool.and_eq_true] at h
  obtain ⟨⟨hs, hp⟩, hc⟩ := h
  intro holds
  have htrue := holds _ (Law.sorted_of hs) (Law.premises_of hp)
  have hfalse := evalTerm_sound I fuel _ [] law.claim _ (of_decide_eq_true hc)
  cases Eval.det htrue hfalse

-- a witnessed law's premises all hold somewhere, under every reading of the opaque functions
theorem witnesses_sound {P : Program} {fuel : Nat} {law : Law} {vals : List Value}
    (h : witnesses P fuel law vals = true) (I : Interp) :
    ∃ ρ : Env, Env.wellSorted P ρ law.params ∧ ∀ p ∈ law.premises, Truth P I ρ p := by
  simp only [witnesses, Bool.and_eq_true] at h
  exact ⟨_, Law.sorted_of h.1, Law.premises_of h.2⟩

end EchoKernel
