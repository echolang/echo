import EchoKernel.Core.Subst
import EchoKernel.Core.Deterministic
import EchoKernel.Core.Typing
import EchoKernel.Law

/-
the logic of partial terms. an atom says that a term is defined, or that two terms are the same
partial value: each has a value exactly when the other does, and it is the same one. truth is
`same p true`, so `same` is the only equality the rules need

a sequent's variables are universally quantified over their sorts. a lemma in a proof's context may
also name variables of the proof it sits in, which it reads from the environment there
-/

namespace EchoKernel

inductive Atom where
  | defined (t : Term)
  | same (t u : Term)
  deriving Repr, Inhabited

def Atom.holds (P : Program) (I : Interp) (ρ : Env) : Atom → Prop
  | .defined t => ∃ v, Eval P I ρ [] t v
  | .same t u => ∀ v, Eval P I ρ [] t v ↔ Eval P I ρ [] u v

def Atom.subst (σ : Nat → Option Term) : Atom → Atom
  | .defined t => .defined (t.subst σ)
  | .same t u => .same (t.subst σ) (u.subst σ)

def Atom.varsIn (p : Nat → Bool) : Atom → Bool
  | .defined t => t.varsIn p
  | .same t u => t.varsIn p && u.varsIn p

def Atom.scoped : Atom → Bool
  | .defined t => t.scoped 0
  | .same t u => t.scoped 0 && u.scoped 0

def Atom.truth (t : Term) : Atom := .same t (.bool true)

structure Sequent where
  vars : List (Nat × Ty)
  hyps : List Atom
  goal : Atom
  deriving Repr, Inhabited

def Sequent.atoms (s : Sequent) : List Atom := s.goal :: s.hyps

-- the environment `ρ` with the listed variables read from `vals` instead
def override (ρ : Env) (names : List Nat) (vals : Env) : Env :=
  fun i => if names.contains i then vals i else ρ i

def Sequent.Valid (P : Program) (I : Interp) (s : Sequent) : Prop :=
  ∀ ρ : Env, Env.wellSorted P ρ s.vars → (∀ h ∈ s.hyps, h.holds P I ρ) → s.goal.holds P I ρ

-- a lemma holds at ρ when it holds for every choice of its own variables, the rest read from ρ
def Sequent.HoldsAt (P : Program) (I : Interp) (ρ : Env) (s : Sequent) : Prop :=
  ∀ vals : Env, Env.wellSorted P (override ρ (s.vars.map (·.1)) vals) s.vars →
    (∀ h ∈ s.hyps, h.holds P I (override ρ (s.vars.map (·.1)) vals)) →
      s.goal.holds P I (override ρ (s.vars.map (·.1)) vals)

def Law.sequent (law : Law) : Sequent :=
  { vars := law.params, hyps := law.premises.map Atom.truth, goal := Atom.truth law.claim }

theorem Atom.truth_holds {P : Program} {I : Interp} {ρ : Env} {t : Term} :
    (Atom.truth t).holds P I ρ ↔ Truth P I ρ t := by
  constructor
  · intro h; exact (h _).mpr .bool
  · intro h v
    constructor
    · intro hv; rw [Eval.det hv h]; exact .bool
    · intro hv; cases hv; exact h

theorem Law.holds_of_valid {P : Program} {I : Interp} {law : Law} (h : law.sequent.Valid P I) :
    law.Holds P I := by
  intro ρ hρ hp
  exact Atom.truth_holds.mp (h ρ hρ (fun a ha => by
    simp only [Law.sequent, List.mem_map] at ha
    obtain ⟨p, hp', rfl⟩ := ha
    exact Atom.truth_holds.mpr (hp p hp')))

theorem Law.valid_of_holds {P : Program} {I : Interp} {law : Law} (h : law.Holds P I) :
    law.sequent.Valid P I := by
  intro ρ hρ hp
  exact Atom.truth_holds.mpr (h ρ hρ (fun p hp' =>
    Atom.truth_holds.mp (hp _ (List.mem_map.mpr ⟨p, hp', rfl⟩))))

theorem override_self {ρ : Env} {names : List Nat} {i : Nat} (h : names.contains i = true) (vals : Env) :
    override ρ names vals i = vals i := by
  simp only [override, h, ite_true]

-- a valid sequent holds wherever it is read
theorem Sequent.Valid.holdsAt {P : Program} {I : Interp} {s : Sequent} (h : s.Valid P I) (ρ : Env) :
    s.HoldsAt P I ρ :=
  fun _ hws hh => h _ hws hh

end EchoKernel
