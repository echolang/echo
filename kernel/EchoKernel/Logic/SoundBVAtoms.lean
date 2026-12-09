import EchoKernel.Logic.SoundBV
import EchoKernel.Core.Transport
import EchoKernel.Core.Fields
import EchoKernel.Core.Preservation

/-
the bit-vector rule over atoms is sound because a defined closed term has one value: the templates
are read in the environment where each atom's variable holds it, which is where the substitution
puts the atoms back (`Eval.subst_iff`), and the plain rule does the rest
-/

namespace EchoKernel
open Std.Tactic.BVDecide

variable {P : Program} {I : Interp}

theorem values_of_defined {ρ : Env} :
    ∀ {atoms : List Term}, (∀ a ∈ atoms, ∃ v, Eval P I ρ [] a v) →
      ∃ vs : List Value, vs.length = atoms.length ∧
        ∀ (j : Nat) a v, atoms[j]? = some a → vs[j]? = some v → Eval P I ρ [] a v
  | [], _ => ⟨[], rfl, fun _ _ _ ha _ => by simp at ha⟩
  | a :: atoms, h => by
    obtain ⟨v, hv⟩ := h a (List.mem_cons_self ..)
    obtain ⟨vs, hl, hvs⟩ := values_of_defined (atoms := atoms) (fun b hb => h b (List.mem_cons_of_mem _ hb))
    refine ⟨v :: vs, by simp [hl], ?_⟩
    intro j b w hb hw
    cases j with
    | zero => simp at hb hw; subst hb; subst hw; exact hv
    | succ j => simp at hb hw; exact hvs j b w hb hw

theorem mapM_some_length {α β : Type} {f : α → Option β} :
    ∀ {xs : List α} {ys : List β}, xs.mapM f = some ys → ys.length = xs.length
  | [], ys, h => by simp at h; subst h; rfl
  | x :: xs, ys, h => by
    rw [List.mapM_cons] at h
    cases hy : f x with
    | none => simp [hy] at h
    | some y =>
    cases hys : xs.mapM f with
    | none => simp [hy, hys] at h
    | some ys' =>
    simp [hy, hys] at h; subst h
    simp [mapM_some_length hys]

theorem mapM_some_get {α β : Type} {f : α → Option β} :
    ∀ {xs : List α} {ys : List β}, xs.mapM f = some ys →
      ∀ {j : Nat} {x : α} {y : β}, xs[j]? = some x → ys[j]? = some y → f x = some y
  | [], _, _, _, _, _, hx, _ => by simp at hx
  | x :: xs, ys, h, j, x', y, hx, hy' => by
    rw [List.mapM_cons] at h
    cases hy : f x with
    | none => simp [hy] at h
    | some y0 =>
    cases hys : xs.mapM f with
    | none => simp [hy, hys] at h
    | some ys' =>
    simp [hy, hys] at h; subst h
    cases j with
    | zero => simp at hx hy'; subst hx; subst hy'; exact hy
    | succ j => simp at hx hy'; exact mapM_some_get hys hx hy'

theorem mem_zip_index {α β : Type} :
    ∀ {xs : List α} {ys : List β} {p : α × β}, p ∈ xs.zip ys → ∃ j : Nat, xs[j]? = some p.1 ∧ ys[j]? = some p.2
  | [], _, _, h => by simp at h
  | _ :: _, [], _, h => by simp at h
  | x :: xs, y :: ys, p, h => by
    simp only [List.zip_cons_cons, List.mem_cons] at h
    rcases h with rfl | h
    · exact ⟨0, rfl, rfl⟩
    · obtain ⟨j, h1, h2⟩ := mem_zip_index h
      exact ⟨j + 1, by simpa using h1, by simpa using h2⟩

-- the variable a substitution by `zs` replaces, at the index `zs` names it, holds that index's value
theorem lookup_zip_index {α β : Type} :
    ∀ {zs : List Nat} {as : List α} {vs : List β} {i : Nat} {a : α},
      zs.length = as.length → as.length = vs.length → (zs.zip as).lookup i = some a →
        ∃ j : Nat, as[j]? = some a ∧ ∃ v, vs[j]? = some v ∧ (zs.zip vs).lookup i = some v
  | [], _, _, _, _, _, _, h => by simp at h
  | _ :: _, [], _, _, _, h1, _, _ => by simp at h1
  | _ :: _, _ :: _, [], _, _, _, h2, _ => by simp at h2
  | z :: zs, a' :: as, v' :: vs, i, a, h1, h2, h => by
    simp only [List.zip_cons_cons, List.lookup] at h ⊢
    by_cases hz : i = z
    · subst hz
      simp at h
      subst h
      exact ⟨0, rfl, v', rfl, by simp⟩
    · have hb : (i == z) = false := by simpa using hz
      simp only [hb] at h ⊢
      obtain ⟨j, hj, v, hv, hl⟩ := lookup_zip_index (by simpa using h1) (by simpa using h2) h
      exact ⟨j + 1, by simpa using hj, v, by simpa using hv, hl⟩

theorem lookup_zip_none {α β : Type} :
    ∀ {zs : List Nat} {as : List α} {vs : List β} {i : Nat},
      zs.length = as.length → as.length = vs.length → (zs.zip as).lookup i = none → (zs.zip vs).lookup i = none
  | [], _, _, _, _, _, _ => by simp
  | _ :: _, [], _, _, h1, _, _ => by simp at h1
  | _ :: _, _ :: _, [], _, _, h2, _ => by simp at h2
  | z :: zs, a' :: as, v' :: vs, i, h1, h2, h => by
    simp only [List.zip_cons_cons, List.lookup] at h ⊢
    by_cases hz : i = z
    · subst hz; simp at h
    · have hb : (i == z) = false := by simpa using hz
      simp only [hb] at h ⊢
      exact lookup_zip_none (by simpa using h1) (by simpa using h2) h

theorem lookup_zip_not_mem {β : Type} :
    ∀ {zs : List Nat} {vs : List β} {i : Nat}, i ∉ zs → (zs.zip vs).lookup i = none
  | [], _, _, _ => by simp
  | _ :: _, [], _, _ => by simp
  | z :: zs, v :: vs, i, h => by
    simp only [List.mem_cons, not_or] at h
    have hb : (i == z) = false := by simpa using h.1
    simp only [List.zip_cons_cons, List.lookup, hb]
    exact lookup_zip_not_mem h.2

theorem lookup_zip_nodup {β : Type} :
    ∀ {zs : List Nat} {vs : List β} {j z : Nat} {v : β},
      zs.Nodup → zs[j]? = some z → vs[j]? = some v → (zs.zip vs).lookup z = some v
  | [], _, _, _, _, _, hz, _ => by simp at hz
  | _ :: _, [], _, _, _, _, _, hv => by simp at hv
  | z' :: zs, v' :: vs, 0, z, v, _, hz, hv => by
    simp at hz hv; subst hz; subst hv; simp
  | z' :: zs, v' :: vs, j + 1, z, v, hnd, hz, hv => by
    simp at hz hv
    have hne : z ≠ z' := fun e => (List.nodup_cons.mp hnd).1 (e ▸ List.mem_of_getElem? hz)
    have hb : (z == z') = false := by simpa using hne
    simp only [List.zip_cons_cons, List.lookup, hb]
    exact lookup_zip_nodup (List.nodup_cons.mp hnd).2 hz hv

theorem getElem?_some_of_length {α β : Type} {xs : List α} {ys : List β} {j : Nat} {x : α}
    (hl : xs.length = ys.length) (h : xs[j]? = some x) : ∃ y, ys[j]? = some y := by
  cases hy : ys[j]? with
  | some y => exact ⟨y, rfl⟩
  | none =>
    have h1 := List.getElem?_eq_none_iff.mp hy
    have h2 : xs[j]? = none := List.getElem?_eq_none_iff.mpr (by omega)
    rw [h2] at h; cases h

-- a rule over templates holds of the atoms put back: each atom's variable holds its value in an
-- environment the templates are read in, which is where the substitution puts the atoms back
theorem rule_atoms (hP : P.wellTyped = true) (hI : I.WellTyped P)
    {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {zs : List Nat} {atoms : List Term} {τs : List Ty}
    (hnd : zs.Nodup) (hfresh : ∀ z ∈ zs, (namesOf vars).contains z = false) (hlen : zs.length = atoms.length)
    (hsc : ∀ a ∈ atoms, a.scoped 0 = true)
    (hτ : atoms.mapM (typeOf P (paramCtx vars) []) = some τs)
    (hdefs : ∀ a ∈ atoms, ∃ v, Eval P I ρ [] a v)
    {templates : List Term} {goal : Term}
    (core : ∀ ρ' : Env, Env.wellSorted P ρ' (vars ++ zs.zip τs) → (∀ p ∈ templates, Eval P I ρ' [] p (.bool true)) →
      (∃ v, Eval P I ρ' [] goal v) → Eval P I ρ' [] goal (.bool true))
    (hps : ∀ p ∈ templates, Eval P I ρ [] (p.subst (substOfList zs atoms)) (.bool true))
    (hdef : ∃ v, Eval P I ρ [] (goal.subst (substOfList zs atoms)) v) :
    Eval P I ρ [] (goal.subst (substOfList zs atoms)) (.bool true) := by
  obtain ⟨vs, hvl, hvs⟩ := values_of_defined hdefs
  have hτl : τs.length = atoms.length := mapM_some_length hτ
  let ρ' : Env := fun i => ((zs.zip vs).lookup i).getD (ρ i)
  have hσ : ∀ i s, substOfList zs atoms i = some s → ∀ stk, Eval P I ρ stk s (ρ' i) := by
    intro i s hs stk
    obtain ⟨j, hj, v, hv, hl⟩ := lookup_zip_index hlen hvl.symm hs
    have hρ'i : ρ' i = v := by simp only [ρ', hl, Option.getD_some]
    rw [hρ'i]
    exact Eval.closed (hsc s (List.mem_of_getElem? hj)) (hvs j s v hj hv)
  have hn : ∀ i, substOfList zs atoms i = none → ρ' i = ρ i := by
    intro i hi
    have hl := lookup_zip_none hlen hvl.symm hi
    simp only [ρ', hl, Option.getD_none]
  have hρ' : Env.wellSorted P ρ' (vars ++ zs.zip τs) := by
    intro v hv
    rcases List.mem_append.mp hv with hv | hv
    · have hin : (namesOf vars).contains v.1 = true := by
        simp only [namesOf, List.contains_iff_mem, List.mem_map]
        exact ⟨v, hv, rfl⟩
      have hnot : v.1 ∉ zs := fun hz => by rw [hfresh v.1 hz] at hin; cases hin
      have hl := lookup_zip_not_mem (vs := vs) hnot
      have hρ'v : ρ' v.1 = ρ v.1 := by simp only [ρ', hl, Option.getD_none]
      rw [hρ'v]
      exact hρ v hv
    · obtain ⟨j, hz, ht⟩ := mem_zip_index hv
      obtain ⟨a, ha⟩ := getElem?_some_of_length (hlen) hz
      obtain ⟨w, hw⟩ := getElem?_some_of_length (hvl.symm) ha
      have hl := lookup_zip_nodup hnd hz hw
      have hρ'v : ρ' v.1 = w := by simp only [ρ', hl, Option.getD_some]
      rw [hρ'v]
      exact Eval.typed hP hI (hvs j a w ha hw) (Env.typed_of_wellSorted hρ) Stack.typed_nil
        (mapM_some_get hτ ha ht)
  have hps' : ∀ p ∈ templates, Eval P I ρ' [] p (.bool true) :=
    fun p hp => (Eval.subst_iff hσ hn).mp (hps p hp)
  have hdef' : ∃ v, Eval P I ρ' [] goal v := by
    obtain ⟨v, hv⟩ := hdef
    exact ⟨v, (Eval.subst_iff hσ hn).mp hv⟩
  exact (Eval.subst_iff hσ hn).mpr (core ρ' hρ' hps' hdef')

theorem rule_bvAtoms (hP : P.wellTyped = true) (hI : I.WellTyped P)
    {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {zs : List Nat} {atoms : List Term} {τs : List Ty}
    (hnd : zs.Nodup) (hfresh : ∀ z ∈ zs, (namesOf vars).contains z = false) (hlen : zs.length = atoms.length)
    (hsc : ∀ a ∈ atoms, a.scoped 0 = true)
    (hτ : atoms.mapM (typeOf P (paramCtx vars) []) = some τs)
    (hdefs : ∀ a ∈ atoms, ∃ v, Eval P I ρ [] a v)
    {templates : List Term} {Ps : List BVLogicalExpr} {goal : Term} {G : BVLogicalExpr} {cert : String}
    (hPs : templates.mapM (bvForm P (paramCtx (vars ++ zs.zip τs))) = some Ps)
    (hG : bvForm P (paramCtx (vars ++ zs.zip τs)) goal = some G)
    (hcert : Reflect.verifyBVExpr (bvQuery P (vars ++ zs.zip τs) Ps G) cert = true)
    (hps : ∀ p ∈ templates, Eval P I ρ [] (p.subst (substOfList zs atoms)) (.bool true))
    (hdef : ∃ v, Eval P I ρ [] (goal.subst (substOfList zs atoms)) v) :
    Eval P I ρ [] (goal.subst (substOfList zs atoms)) (.bool true) :=
  rule_atoms hP hI hρ hnd hfresh hlen hsc hτ hdefs
    (fun _ hρ' hps' hdef' => rule_bvDecide hρ' hPs hG hcert hps' hdef') hps hdef

end EchoKernel
