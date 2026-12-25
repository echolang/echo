import EchoKernel.Logic.Check
import EchoKernel.Core.Fields
import EchoKernel.Core.Preservation

/-
the facts the soundness proof keeps reaching for: what `beq` promises, how a parameter list's
lookups line up with the values bound to it, and substitution read atom by atom
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

theorem Atom.eq_of_beq : ∀ {a b : Atom}, a.beq b = true → a = b
  | .defined t, .defined t', h => by simp only [Atom.beq] at h; rw [Term.eq_of_beq h]
  | .same t u, .same t' u', h => by
    simp only [Atom.beq, Bool.and_eq_true] at h; rw [Term.eq_of_beq h.1, Term.eq_of_beq h.2]
  | .defined _, .same .., h => by simp [Atom.beq] at h
  | .same .., .defined _, h => by simp [Atom.beq] at h

theorem Atom.eq_of_beqList : ∀ {as bs : List Atom}, Atom.beqList as bs = true → as = bs
  | [], [], _ => rfl
  | a :: as, b :: bs, h => by
    simp only [Atom.beqList, Bool.and_eq_true] at h
    rw [Atom.eq_of_beq h.1, Atom.eq_of_beqList h.2]
  | [], _ :: _, h => by simp [Atom.beqList] at h
  | _ :: _, [], h => by simp [Atom.beqList] at h

-- a variable's sort is the one the sequent lists for it, when no name is listed twice
theorem lookup_of_mem_nodup : ∀ {vars : List (Nat × Ty)} {q : Nat} {τ : Ty},
    (vars.map (·.1)).Nodup → (q, τ) ∈ vars → vars.lookup q = some τ
  | [], _, _, _, h => by simp at h
  | (x, σ) :: vars, q, τ, hnd, h => by
    simp only [List.map, List.nodup_cons, List.mem_map] at hnd
    simp only [List.lookup]
    rcases List.mem_cons.mp h with h1 | h1
    · cases h1; simp
    · have hne : q ≠ x := fun hqx => hnd.1 ⟨(q, τ), h1, hqx⟩
      have : (q == x) = false := by simpa using hne
      simp only [this]
      exact lookup_of_mem_nodup hnd.2 h1

theorem mem_of_lookup : ∀ {vars : List (Nat × Ty)} {q : Nat} {τ : Ty}, vars.lookup q = some τ → (q, τ) ∈ vars
  | [], _, _, h => by simp at h
  | (x, σ) :: vars, q, τ, h => by
    simp only [List.lookup] at h
    by_cases hq : q = x
    · subst hq; simp at h; subst h; simp
    · have : (q == x) = false := by simpa using hq
      simp only [this] at h
      exact List.mem_cons_of_mem _ (mem_of_lookup h)

theorem Env.typed_of_wellSorted {ρ : Env} {vars : List (Nat × Ty)} (h : Env.wellSorted P ρ vars) :
    Env.typed P (paramCtx vars) ρ :=
  fun _ _ hi => h _ (mem_of_lookup hi)

theorem evalList_of_defined {ρ : Env} {stk : Stack} :
    ∀ {args : List Term}, (∀ a ∈ args, ∃ v, Eval P I ρ stk a v) → ∃ vs, EvalList P I ρ stk args vs
  | [], _ => ⟨[], .nil⟩
  | a :: args, h => by
    obtain ⟨v, hv⟩ := h a (List.mem_cons_self ..)
    obtain ⟨vs, hvs⟩ := evalList_of_defined (args := args) (fun b hb => h b (List.mem_cons_of_mem _ hb))
    exact ⟨v :: vs, .cons hv hvs⟩

theorem EvalList.length {ρ : Env} {stk : Stack} :
    ∀ {args : List Term} {vs : List Value}, EvalList P I ρ stk args vs → args.length = vs.length
  | [], [], _ => rfl
  | _ :: _, _ :: _, .cons _ h => by simp [EvalList.length h]

theorem EvalList.closed_all {ρ : Env} :
    ∀ {args : List Term} {vs : List Value}, Term.scopedList 0 args = true → EvalList P I ρ [] args vs →
      ∀ stk, EvalList P I ρ stk args vs
  | _, _, hs, h, _ => EvalList.closed hs h

-- what a parameter list maps a name to, against what the evaluated arguments bind it to
theorem zip_lookup_eval {ρ : Env} {stk : Stack} :
    ∀ {names : List Nat} {args : List Term} {vs : List Value} {i : Nat} {a : Term},
      EvalList P I ρ stk args vs → (names.zip args).lookup i = some a →
        ∃ w, (names.zip vs).lookup i = some w ∧ Eval P I ρ stk a w
  | [], _, _, _, _, _, h => by simp at h
  | _ :: _, [], _, _, _, _, h => by simp at h
  | n :: names, b :: args, w :: vs, i, a, .cons hb hvs, h => by
    simp only [List.zip_cons_cons, List.lookup] at h ⊢
    by_cases hi : i = n
    · subst hi; simp at h ⊢; subst h; exact hb
    · have : (i == n) = false := by simpa using hi
      simp only [this] at h ⊢
      exact zip_lookup_eval hvs h

theorem zip_lookup_none :
    ∀ {names : List Nat} {args : List Term} {i : Nat}, names.length ≤ args.length →
      (names.zip args).lookup i = none → names.contains i = false
  | [], _, _, _, _ => rfl
  | n :: names, [], _, hl, _ => by simp at hl
  | n :: names, b :: args, i, hl, h => by
    simp only [List.zip_cons_cons, List.lookup] at h
    by_cases hi : i = n
    · subst hi; simp at h
    · have : (i == n) = false := by simpa using hi
      simp only [this] at h
      simp only [List.contains_cons, Bool.or_eq_false_iff]
      exact ⟨by simpa using hi, zip_lookup_none (by simp at hl; omega) h⟩

theorem zip_lookup_some :
    ∀ {names : List Nat} {args : List Term} {i : Nat} {a : Term},
      (names.zip args).lookup i = some a → names.contains i = true
  | [], _, _, _, h => by simp at h
  | _ :: _, [], _, _, h => by simp at h
  | n :: names, b :: args, i, a, h => by
    simp only [List.zip_cons_cons, List.lookup] at h
    by_cases hi : i = n
    · subst hi; simp
    · have : (i == n) = false := by simpa using hi
      simp only [this] at h
      simp only [List.contains_cons, Bool.or_eq_true]
      exact Or.inr (zip_lookup_some h)

-- substitution, atom by atom
theorem Atom.holds_subst {σ : Nat → Option Term} {ρ ρ' : Env} {A : Atom}
    (hσ : ∀ i s, σ i = some s → ∀ stk, Eval P I ρ stk s (ρ' i))
    (hn : ∀ i, σ i = none → ρ' i = ρ i) :
    (A.subst σ).holds P I ρ ↔ A.holds P I ρ' := by
  cases A with
  | defined t =>
    simp only [Atom.subst, Atom.holds]
    exact exists_congr fun v => Eval.subst_iff hσ hn
  | same t u =>
    simp only [Atom.subst, Atom.holds]
    exact forall_congr' fun v => by rw [Eval.subst_iff hσ hn, Eval.subst_iff hσ hn]

-- the frame property, atom by atom
theorem Atom.holds_frame {p : Nat → Bool} {ρ ρ' : Env} {A : Atom} (hag : ∀ i, p i = true → ρ i = ρ' i)
    (hp : A.varsIn p = true) : A.holds P I ρ ↔ A.holds P I ρ' := by
  have fr : ∀ t : Term, t.varsIn p = true → ∀ v, Eval P I ρ [] t v ↔ Eval P I ρ' [] t v :=
    fun t ht v => ⟨Eval.frame hag ht, Eval.frame (fun i hi => (hag i hi).symm) ht⟩
  cases A with
  | defined t => simp only [Atom.varsIn] at hp; exact exists_congr fun v => fr t hp v
  | same t u =>
    simp only [Atom.varsIn, Bool.and_eq_true] at hp
    simp only [Atom.holds]
    exact forall_congr' fun v => by rw [fr t hp.1, fr u hp.2]

-- a constructor that has fields is one of its datatype's
theorem ctor_lt_of_ctorFields {d c : Nat} {D : Datatype} {tys : List Ty}
    (hD : P.datatypes[d]? = some D) (h : P.ctorFields? d c = some tys) : c < D.ctors.length := by
  cases hC : D.ctors[c]? with
  | none => simp [Program.ctorFields?, hD, hC] at h
  | some _ => exact (List.getElem?_eq_some_iff.mp hC).1

end EchoKernel
