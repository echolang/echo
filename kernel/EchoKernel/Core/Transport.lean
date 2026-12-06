import EchoKernel.Core.Subst
import EchoKernel.Core.Deterministic

/-
one lemma behind substitution, replacement and the frame property: if what each variable becomes on
the left evaluates to v only where it does on the right, the whole term does too. the term's own
structure is the same on both sides, so only the variables can tell the two apart
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

def VarsRelate (P : Program) (I : Interp) (p : Nat → Bool) (ρ₁ : Env) (σ₁ : Nat → Option Term)
    (ρ₂ : Env) (σ₂ : Nat → Option Term) : Prop :=
  ∀ i ty stk v, p i = true →
    Eval P I ρ₁ stk ((Term.var i ty).subst σ₁) v → Eval P I ρ₂ stk ((Term.var i ty).subst σ₂) v

private theorem varsIn_match {p : Nat → Bool} {ty : Ty} {s : Term} {arms : List Term}
    (h : (Term.match ty s arms).varsIn p = true) :
    s.varsIn p = true ∧ ∀ a ∈ arms, a.varsIn p = true := by
  simp only [Term.varsIn, Bool.and_eq_true] at h
  exact ⟨h.1, Term.varsInList_iff.mp h.2⟩

mutual
  theorem Eval.transport {p : Nat → Bool} {ρ₁ ρ₂ : Env} {σ₁ σ₂ : Nat → Option Term}
      (h : VarsRelate P I p ρ₁ σ₁ ρ₂ σ₂) {stk : Stack} {u : Term} {v : Value}
      (hu : Eval P I ρ₁ stk u v) :
      ∀ t : Term, t.varsIn p = true → t.subst σ₁ = u → Eval P I ρ₂ stk (t.subst σ₂) v :=
    match hu with
    | .var => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .var)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .field hs hf => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .field hs hf)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
        exact .field hs hf
    | .int => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .int)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
        exact .int
    | .bool => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .bool)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
        exact .bool
    | .ctor ha => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .ctor ha)
        case ctor d c args =>
          simp only [Term.subst, Term.ctor.injEq] at ht
          obtain ⟨rfl, rfl, hargs⟩ := ht
          simp only [Term.varsIn] at hp
          simp only [Term.subst]
          exact .ctor (EvalList.transport h ha args hp hargs)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .app hf hb ha hl hbody => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .app hf hb ha hl hbody)
        case app fn ty args =>
          simp only [Term.subst, Term.app.injEq] at ht
          obtain ⟨rfl, rfl, hargs⟩ := ht
          simp only [Term.varsIn] at hp
          simp only [Term.subst]
          exact .app hf hb (EvalList.transport h ha args hp hargs) hl hbody
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .opaqueApp hf hb ha => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .opaqueApp hf hb ha)
        case app fn ty args =>
          simp only [Term.subst, Term.app.injEq] at ht
          obtain ⟨rfl, rfl, hargs⟩ := ht
          simp only [Term.varsIn] at hp
          simp only [Term.subst]
          exact .opaqueApp hf hb (EvalList.transport h ha args hp hargs)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .matchArm hs ha harm => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .matchArm hs ha harm)
        case «match» ty s arms =>
          simp only [Term.subst, Term.match.injEq] at ht
          obtain ⟨rfl, hseq, harms⟩ := ht
          have ⟨hps, hpa⟩ := varsIn_match hp
          rw [← harms, Term.substList_eq_map, List.getElem?_map, Option.map_eq_some_iff] at ha
          obtain ⟨a, harc, haeq⟩ := ha
          simp only [Term.subst]
          refine .matchArm (Eval.transport h hs s hps hseq) ?_
            (Eval.transport h harm a (hpa a (List.mem_of_getElem? harc)) haeq)
          rw [Term.substList_eq_map, List.getElem?_map, harc]; rfl
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .iteTrue htest hthen => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .iteTrue htest hthen)
        case ite c a b =>
          simp only [Term.subst, Term.ite.injEq] at ht
          simp only [Term.varsIn, Bool.and_eq_true] at hp
          simp only [Term.subst]
          exact .iteTrue (Eval.transport h htest c hp.1.1 ht.1) (Eval.transport h hthen a hp.1.2 ht.2.1)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .iteFalse htest helse => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .iteFalse htest helse)
        case ite c a b =>
          simp only [Term.subst, Term.ite.injEq] at ht
          simp only [Term.varsIn, Bool.and_eq_true] at hp
          simp only [Term.subst]
          exact .iteFalse (Eval.transport h htest c hp.1.1 ht.1) (Eval.transport h helse b hp.2 ht.2.2)
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .un ha e => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .un ha e)
        case un op ty aty a =>
          simp only [Term.subst, Term.un.injEq] at ht
          obtain ⟨rfl, rfl, rfl, haeq⟩ := ht
          simp only [Term.varsIn] at hp
          simp only [Term.subst]
          exact .un (Eval.transport h ha a hp haeq) e
        all_goals (simp only [Term.subst] at ht <;> cases ht)
    | .bin ha hb e => fun t hp ht => by
        cases t
        case var i ty => exact h i ty _ _ hp (by rw [ht]; exact .bin ha hb e)
        case bin op ty aty a b =>
          simp only [Term.subst, Term.bin.injEq] at ht
          obtain ⟨rfl, rfl, rfl, haeq, hbeq⟩ := ht
          simp only [Term.varsIn, Bool.and_eq_true] at hp
          simp only [Term.subst]
          exact .bin (Eval.transport h ha a hp.1 haeq) (Eval.transport h hb b hp.2 hbeq) e
        all_goals (simp only [Term.subst] at ht <;> cases ht)

  theorem EvalList.transport {p : Nat → Bool} {ρ₁ ρ₂ : Env} {σ₁ σ₂ : Nat → Option Term}
      (h : VarsRelate P I p ρ₁ σ₁ ρ₂ σ₂) {stk : Stack} {us : List Term} {vs : List Value}
      (hu : EvalList P I ρ₁ stk us vs) :
      ∀ ts : List Term, Term.varsInList p ts = true → Term.substList σ₁ ts = us →
        EvalList P I ρ₂ stk (Term.substList σ₂ ts) vs :=
    match hu with
    | .nil => fun ts _ ht => by
        cases ts with
        | nil => exact .nil
        | cons t ts => simp [Term.substList] at ht
    | .cons hv hvs => fun ts hp ht => by
        cases ts with
        | nil => simp [Term.substList] at ht
        | cons t ts =>
          simp only [Term.substList, List.cons.injEq] at ht
          simp only [Term.substList, Term.varsInList, Bool.and_eq_true] at hp ⊢
          exact .cons (Eval.transport h hv t hp.1 ht.1) (EvalList.transport h hvs ts hp.2 ht.2)
end

mutual
  theorem Term.subst_none : ∀ t : Term, t.subst (fun _ => none) = t
    | .var _ _ => rfl
    | .field .. => rfl
    | .int .. => rfl
    | .bool _ => rfl
    | .ctor _ _ args => by simp only [Term.subst, Term.substList_none args]
    | .app _ _ args => by simp only [Term.subst, Term.substList_none args]
    | .match _ s arms => by simp only [Term.subst, Term.subst_none s, Term.substList_none arms]
    | .ite c t e => by simp only [Term.subst, Term.subst_none c, Term.subst_none t, Term.subst_none e]
    | .un _ _ _ a => by simp only [Term.subst, Term.subst_none a]
    | .bin _ _ _ a b => by simp only [Term.subst, Term.subst_none a, Term.subst_none b]
    | .stop _ => rfl

  theorem Term.substList_none : ∀ ts : List Term, Term.substList (fun _ => none) ts = ts
    | [] => rfl
    | t :: ts => by simp only [Term.substList, Term.subst_none t, Term.substList_none ts]
end

mutual
  theorem Term.varsIn_true : ∀ t : Term, t.varsIn (fun _ => true) = true
    | .var _ _ => rfl
    | .field .. => rfl
    | .int .. => rfl
    | .bool _ => rfl
    | .ctor _ _ args => by simp only [Term.varsIn, Term.varsInList_true args]
    | .app _ _ args => by simp only [Term.varsIn, Term.varsInList_true args]
    | .match _ s arms => by simp only [Term.varsIn, Term.varsIn_true s, Term.varsInList_true arms]; rfl
    | .ite c t e => by
        simp only [Term.varsIn, Term.varsIn_true c, Term.varsIn_true t, Term.varsIn_true e]; rfl
    | .un _ _ _ a => by simp only [Term.varsIn, Term.varsIn_true a]
    | .bin _ _ _ a b => by simp only [Term.varsIn, Term.varsIn_true a, Term.varsIn_true b]; rfl
    | .stop _ => rfl

  theorem Term.varsInList_true : ∀ ts : List Term, Term.varsInList (fun _ => true) ts = true
    | [] => rfl
    | t :: ts => by simp only [Term.varsInList, Term.varsIn_true t, Term.varsInList_true ts]; rfl
end

-- a term means the same under two environments that agree on the variables it names
theorem Eval.frame {p : Nat → Bool} {ρ ρ' : Env} {stk : Stack} {t : Term} {v : Value}
    (hag : ∀ i, p i = true → ρ i = ρ' i) (hp : t.varsIn p = true) (h : Eval P I ρ stk t v) :
    Eval P I ρ' stk t v := by
  have := Eval.transport (σ₁ := fun _ => none) (σ₂ := fun _ => none) (ρ₂ := ρ')
    (fun i ty stk v hi hv => by
      simp only [Term.subst] at hv ⊢
      cases hv; rw [hag i hi]; exact .var) h t hp (Term.subst_none t)
  rwa [Term.subst_none] at this

/-
substitution is evaluation in an environment where each substituted variable holds what its term
evaluates to. a substituted term must have that value whatever the stack: one with a field
reference of its own would not
-/
theorem Eval.subst_iff {σ : Nat → Option Term} {ρ ρ' : Env} {stk : Stack} {t : Term} {v : Value}
    (hσ : ∀ i s, σ i = some s → ∀ stk, Eval P I ρ stk s (ρ' i))
    (hn : ∀ i, σ i = none → ρ' i = ρ i) :
    Eval P I ρ stk (t.subst σ) v ↔ Eval P I ρ' stk t v := by
  constructor
  · intro h
    have := Eval.transport (p := fun _ => true) (σ₂ := fun _ => none) (ρ₂ := ρ')
      (fun i ty stk v _ hv => by
        simp only [Term.subst] at hv ⊢
        cases hi : σ i with
        | some s => rw [hi] at hv; rw [Eval.det hv (hσ i s hi stk)]; exact .var
        | none => rw [hi] at hv; cases hv; rw [← hn i hi]; exact .var) h t (Term.varsIn_true t) rfl
    rwa [Term.subst_none] at this
  · intro h
    exact Eval.transport (p := fun _ => true) (σ₁ := fun _ => none) (ρ₂ := ρ)
      (fun i ty stk v _ hv => by
        simp only [Term.subst] at hv ⊢
        cases hv
        cases hi : σ i with
        | some s => exact hσ i s hi stk
        | none => rw [hn i hi]; exact .var) h t (Term.varsIn_true t) (Term.subst_none t)

-- a term may be swapped for one that has every value it has: replacement needs no value at all
theorem Eval.replace {ρ : Env} {z : Nat} {a b : Term} {stk : Stack} {t : Term} {v : Value}
    (hab : ∀ stk v, Eval P I ρ stk a v → Eval P I ρ stk b v)
    (h : Eval P I ρ stk (t.subst (single z a)) v) : Eval P I ρ stk (t.subst (single z b)) v :=
  Eval.transport (p := fun _ => true)
    (fun i ty stk v _ hv => by
      by_cases hi : i = z
      · simp only [Term.subst, single, hi, ite_true] at hv ⊢; exact hab stk v hv
      · simp only [Term.subst, single, hi, ite_false] at hv ⊢; exact hv) h t (Term.varsIn_true t) rfl

end EchoKernel
