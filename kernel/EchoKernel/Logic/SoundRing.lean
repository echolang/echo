import EchoKernel.Logic.SoundBV

/-
the ring rule is sound because the translation is: a term it reads evaluates to the n-bit vector its
polynomial denotes, with each variable read from the environment. `Expr.denote_toPoly` does the rest
-/

namespace EchoKernel
open Lean.Grind

variable {P : Program} {I : Interp}

def RingOk (Γ : Ctx) (ρ : Env) (w : Nat) (ctx : CommRing.Context (BitVec w)) : Prop :=
  ∀ i ty, Γ i = some ty → ctx.get i = BitVec.ofNat w (natOf (ρ i))

theorem ringExpr_sound {Γ : Ctx} {ρ : Env} {w : Nat} {ctx : CommRing.Context (BitVec w)}
    (hρ : Env.typed P Γ ρ) (hc : RingOk Γ ρ w ctx) :
    ∀ (t : Term) {e : CommRing.Expr}, ringExpr Γ w t = some e →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v → v = .int (e.denote ctx).toNat
  | .var i ty, e, h, stk, v, hv => by
    cases ty <;> simp only [ringExpr] at h <;> try contradiction
    split at h
    · rename_i hcond
      obtain ⟨hΓ, rfl⟩ := hcond
      cases h; cases hv
      have hty := hρ i _ hΓ
      cases hvi : ρ i <;> rw [hvi] at hty <;> simp [Value.hasTy] at hty
      rename_i n
      simp [CommRing.Expr.denote, CommRing.Var.denote, hc i _ hΓ, hvi, natOf, Nat.mod_eq_of_lt hty]
    · cases h
  | .int ty n, e, h, stk, v, hv => by
    cases ty <;> simp only [ringExpr] at h <;> try contradiction
    split at h
    · rename_i hw; subst hw; cases h; cases hv; simp [CommRing.Expr.denote, Ty.width]
    · cases h
  | .bin op ty aty a b, e, h, stk, v, hv => by
    cases ty <;> cases aty <;> simp only [ringExpr] at h <;> try contradiction
    split at h
    · rename_i hcond
      obtain ⟨rfl, rfl⟩ := hcond
      split at h
      · rename_i A B hA hB
        cases hv with
        | bin hva hvb happ =>
          have e1 := ringExpr_sound hρ hc a hA hva
          have e2 := ringExpr_sound hρ hc b hB hvb
          subst e1; subst e2
          cases op <;> simp at h <;> subst h <;> simp [applyBin, Ty.width] at happ <;> subst happ <;>
            simp [CommRing.Expr.denote, Bits.add, Bits.sub, Bits.mul, bv_ofNat_toNat]
      · cases h
    · cases h
  | .un op ty aty a, e, h, stk, v, hv => by
    cases op <;> cases ty <;> cases aty <;> simp only [ringExpr] at h <;> try contradiction
    split at h
    · rename_i hcond
      obtain ⟨rfl, rfl⟩ := hcond
      cases hA : ringExpr Γ _ a <;> rw [hA] at h <;> simp at h
      subst h
      cases hv with
      | un hva happ =>
        have e1 := ringExpr_sound hρ hc a hA hva
        subst e1
        simp [applyUn, Ty.width] at happ; subst happ
        simp [CommRing.Expr.denote, Bits.neg, bv_ofNat_toNat]
    · cases h
  | .field .., _, h, _, _, _ | .bool _, _, h, _, _, _ | .ctor .., _, h, _, _, _
  | .app .., _, h, _, _, _ | .match .., _, h, _, _, _ | .ite .., _, h, _, _, _
  | .stop _, _, h, _, _, _ => by simp [ringExpr] at h

theorem rule_ring {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars) {w : Nat}
    {t u : Term} {e₁ e₂ : CommRing.Expr}
    (h₁ : ringExpr (paramCtx vars) w t = some e₁) (h₂ : ringExpr (paramCtx vars) w u = some e₂)
    (hpoly : e₁.toPoly = e₂.toPoly)
    (dt : ∃ v, Eval P I ρ [] t v) (du : ∃ v, Eval P I ρ [] u v) : (Atom.same t u).holds P I ρ := by
  let N := (namesOf vars).foldr max 0
  let ctx : CommRing.Context (BitVec w) := chainArray (fun i => BitVec.ofNat w (natOf (ρ i))) 0 N
  have hc : RingOk (paramCtx vars) ρ w ctx := by
    intro i ty hi
    have hmem : i ∈ namesOf vars := List.mem_map.mpr ⟨(i, ty), mem_of_lookup hi, rfl⟩
    exact chainArray_get _ N 0 i (Nat.zero_le _) (by simpa using le_foldr_max hmem)
  have hΓ := Env.typed_of_wellSorted hρ
  obtain ⟨vt, hvt⟩ := dt
  obtain ⟨vu, hvu⟩ := du
  have et := ringExpr_sound (I := I) hΓ hc t h₁ hvt
  have eu := ringExpr_sound (I := I) hΓ hc u h₂ hvu
  have heq : vt = vu := by
    rw [et, eu, ← CommRing.Expr.denote_toPoly, ← CommRing.Expr.denote_toPoly, hpoly]
  subst heq
  intro v
  exact ⟨fun h => by rw [Eval.det h hvt]; exact hvu, fun h => by rw [Eval.det h hvu]; exact hvt⟩

end EchoKernel
