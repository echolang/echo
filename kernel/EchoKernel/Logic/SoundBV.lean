import EchoKernel.Logic.Lemmas

/-
the bit-vector rule is sound because the translation is: every term it reads evaluates, in Echo, to
what its bit-vector formula evaluates to under the assignment that packs the environment. Std's
`unsat_of_verifyBVExpr_eq_true` does the rest
-/

namespace EchoKernel
open Std.Tactic.BVDecide

variable {P : Program} {I : Interp}

def natOf : Value → Nat
  | .int n => n
  | .bool b => if b then 1 else 0
  | .data .. => 0

def pack (v : Value) : BVExpr.PackedBitVec := ⟨BitVec.ofNat 64 (natOf v)⟩

def chainArray {α : Type} (f : Nat → α) : Nat → Nat → Lean.RArray α
  | i, 0 => .leaf (f i)
  | i, k + 1 => .branch (i + 1) (.leaf (f i)) (chainArray f (i + 1) k)

theorem chainArray_get {α : Type} (f : Nat → α) :
    ∀ (k i n : Nat), i ≤ n → n ≤ i + k → (chainArray f i k).get n = f n := by
  intro k
  induction k with
  | zero => intro i n h1 h2; have : n = i := by omega
            subst this; rw [Lean.RArray.get_eq_getImpl]; rfl
  | succ k ih =>
    intro i n h1 h2
    rw [Lean.RArray.get_eq_getImpl]
    simp only [chainArray, Lean.RArray.getImpl]
    split
    · have : n = i := by omega
      subst this; rfl
    · rw [← Lean.RArray.get_eq_getImpl]; exact ih (i + 1) n (by omega) (by omega)

def AssignOk (Γ : Ctx) (ρ : Env) (assign : BVExpr.Assignment) : Prop :=
  ∀ i ty, Γ i = some ty → assign.get i = pack (ρ i)

theorem partialOp_some {d : Bool} {n : Nat} {v : Value} (h : partialOp d n = some v) : v = .int n := by
  cases d <;> simp [partialOp] at h; exact h.symm

theorem bv_ofNat_toNat {w : Nat} (A : BitVec w) : Bits.bv w A.toNat = A := by
  simp [Bits.bv, BitVec.ofNat_toNat]

theorem bvTerm_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
    (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) :
    ∀ (t : Term) {w : Nat} {A : BVExpr w}, bvTerm Γ w t = some A →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v → v = .int (A.eval assign).toNat
  | .var i ty, w, A, h, stk, v, hv => by
    cases ty <;> simp only [bvTerm] at h <;> try contradiction
    rename_i w' s
    split at h
    · rename_i hc
      obtain ⟨hΓ, rfl, hw⟩ := hc
      cases h
      cases hv
      have hty := hρ i _ hΓ
      cases hvi : ρ i <;> rw [hvi] at hty <;> simp [Value.hasTy] at hty
      rename_i n
      have hg : BVExpr.Assignment.get assign i = pack (.int n) := by rw [← hvi]; exact ha i _ hΓ
      simp only [BVExpr.eval_var]
      generalize BVExpr.Assignment.get assign i = p at hg ⊢
      subst hg
      simp only [pack, natOf, BitVec.truncate_eq_setWidth, BitVec.setWidth_ofNat_of_le hw,
        BitVec.toNat_ofNat, Nat.mod_eq_of_lt hty]
    · cases h
  | .int ty n, w, A, h, stk, v, hv => by
    cases ty <;> simp only [bvTerm] at h <;> try contradiction
    split at h
    · rename_i hw; subst hw; cases h; cases hv; simp [Ty.width]
    · cases h
  | .bin op ty aty a b, w, A, h, stk, v, hv => by
    cases ty <;> cases aty <;> simp only [bvTerm] at h <;> try contradiction
    split at h
    · rename_i hc
      obtain ⟨rfl, rfl⟩ := hc
      split at h
      · rename_i A' B' hA hB
        cases hv with
        | bin hva hvb happ =>
          have e1 := bvTerm_sound hρ ha a hA hva
          have e2 := bvTerm_sound hρ ha b hB hvb
          subst e1; subst e2
          cases op
          case div | rem | shl | shr =>
            simp at h
            subst h
            simp only [applyBin, Ty.width, Ty.signed] at happ
            obtain rfl := partialOp_some happ
            first
              | (split <;> rename_i hs <;>
                  simp [hs, Bits.div, Bits.rem, Bits.shr, bv_ofNat_toNat, BVBinOp.eval, bvSdiv, bvSrem, bvAbs,
                    bvMask, bvSub, BVUnOp.eval_arithShiftRightConst, BitVec.sub_eq_add_neg, BitVec.neg_eq_not_add,
                    BVLemmas.sdiv_masked, BVLemmas.srem_masked, Nat.mod_eq_of_lt (BitVec.isLt _),
                    BitVec.ushiftRight_eq', BitVec.sshiftRight_eq'])
              | simp [Bits.shl, bv_ofNat_toNat, Nat.mod_eq_of_lt (BitVec.isLt _), BitVec.shiftLeft_eq']
          all_goals (simp at h <;> subst h <;> simp [applyBin, Ty.width] at happ <;> subst happ <;>
            simp [Bits.add, Bits.sub, Bits.mul, Bits.bitAnd, Bits.bitOr, Bits.bitXor, bv_ofNat_toNat,
              BVBinOp.eval, BVUnOp.eval, BitVec.sub_eq_add_neg, BitVec.neg_eq_not_add])
      · cases h
    · cases h
  | .un op ty aty a, w, A, h, stk, v, hv => by
    cases op
    case cast =>
      cases ty <;> cases aty <;> simp only [bvTerm] at h <;> try contradiction
      rename_i w1 s1 w2 s2
      split at h
      · rename_i hc
        obtain ⟨rfl, _⟩ := hc
        cases hA : bvTerm Γ w2 a <;> rw [hA] at h <;> simp at h
        rename_i A'
        subst h
        cases hv with
        | un hva happ =>
          have e1 := bvTerm_sound hρ ha a hA hva
          subst e1
          simp [applyUn, Ty.width, Ty.signed] at happ
          subst happ
          simp only [Bits.cast, bv_ofNat_toNat, Value.int.injEq]
          unfold bvCast
          by_cases hle : w1 ≤ w2
          · rw [dif_pos hle, BVExpr.eval_extract, ← BVLemmas.cast_narrow s2 _ hle]
            cases s2 <;> simp
          · rw [dif_neg hle]
            cases s2
            · simp only [Bool.false_eq_true, ite_false, BVExpr.eval]
              rw [BVLemmas.cast_zero _ (by omega) (by omega)]
            · simp only [ite_true, BVExpr.eval]
              rw [BVLemmas.cast_sign _ (by omega) (by omega) (by omega)]
      · cases h
    all_goals
      cases ty <;> cases aty <;> simp only [bvTerm] at h <;> try contradiction
      split at h
      · rename_i hc
        obtain ⟨rfl, rfl⟩ := hc
        split at h
        · rename_i A' hA
          cases hv with
          | un hva happ =>
            have e1 := bvTerm_sound hρ ha a hA hva
            subst e1
            simp at h <;> subst h <;> simp [applyUn, Ty.width] at happ <;> subst happ <;>
              simp [Bits.neg, Bits.bitNot, bv_ofNat_toNat, BVBinOp.eval, BVUnOp.eval, BitVec.neg_eq_not_add]
        · cases h
      · cases h
  | .field .., _, _, h, _, _, _ | .bool _, _, _, h, _, _, _ | .ctor .., _, _, h, _, _, _
  | .app .., _, _, h, _, _, _ | .match .., _, _, h, _, _, _ | .ite .., _, _, h, _, _, _
  | .stop _, _, _, h, _, _, _ => by simp [bvTerm] at h

theorem decide_eq_beq_bool (a b : Bool) : decide (a = b) = (a == b) := by
  cases a <;> cases b <;> rfl

theorem bvLt_sound {w : Nat} {s : Bool} {A B : BVExpr w} {assign : BVExpr.Assignment} :
    (bvLt w s A B).eval assign =
      Bits.lt s w (A.eval assign).toNat (B.eval assign).toNat := by
  cases s <;> simp [bvLt, Bits.lt, bv_ofNat_toNat, BVLogicalExpr.eval, BVPred.eval, BVBinPred.eval,
    BitVec.slt_eq_ult, BitVec.msb_eq_getLsbD_last, Gate.eval]

theorem bvLe_sound {w : Nat} {s : Bool} {A B : BVExpr w} {assign : BVExpr.Assignment} :
    BVLogicalExpr.eval assign (.not (bvLt w s B A)) =
      Bits.le s w (A.eval assign).toNat (B.eval assign).toNat := by
  have := bvLt_sound (s := s) (A := B) (B := A) (assign := assign)
  simp only [BVLogicalExpr.eval, BoolExpr.eval] at this ⊢
  rw [this]
  cases s <;> simp [Bits.le, Bits.lt, bv_ofNat_toNat, BitVec.ule_eq_not_ult, BitVec.sle_eq_not_slt]

theorem bvForm_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
    (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) :
    ∀ (t : Term) {F : BVLogicalExpr}, bvForm Γ t = some F →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v → v = .bool (F.eval assign)
  | .bool b, F, h, stk, v, hv => by
    simp only [bvForm, Option.some.injEq] at h; subst h; cases hv; rfl
  | .un op ty aty p, F, h, stk, v, hv => by
    cases op <;> cases ty <;> cases aty <;> simp only [bvForm] at h <;> try contradiction
    cases hP : bvForm Γ p <;> rw [hP] at h <;> simp at h
    subst h
    cases hv with
    | un hvp happ =>
      have e := bvForm_sound hρ ha p hP hvp
      subst e
      simp [applyUn] at happ; subst happ
      simp [BVLogicalExpr.eval]
  | .ite c t e, F, h, stk, v, hv => by
    simp only [bvForm] at h
    split at h
    · rename_i C T E hC hT hE
      cases h
      cases hv with
      | iteTrue hc ht =>
        have ec := bvForm_sound hρ ha c hC hc
        rw [bvForm_sound hρ ha t hT ht]
        simp [BVLogicalExpr.eval, BoolExpr.eval] at ec
        simp [BVLogicalExpr.eval, BoolExpr.eval, ec]
      | iteFalse hc he =>
        have ec := bvForm_sound hρ ha c hC hc
        rw [bvForm_sound hρ ha e hE he]
        simp [BVLogicalExpr.eval, BoolExpr.eval] at ec
        simp [BVLogicalExpr.eval, BoolExpr.eval, ec]
    · cases h
  | .bin op ty aty a b, F, h, stk, v, hv => by
    cases op <;> cases ty <;> cases aty <;> simp only [bvForm] at h <;> try contradiction
    all_goals (split at h)
    all_goals (try contradiction)
    · rename_i P' Q hP hQ
      cases h
      cases hv with
      | bin hvp hvq happ =>
        have e1 := bvForm_sound hρ ha a hP hvp
        have e2 := bvForm_sound hρ ha b hQ hvq
        subst e1; subst e2
        simp [applyBin] at happ; subst happ
        simp only [BVLogicalExpr.eval, BoolExpr.eval, Gate.eval, Value.bool.injEq]
        exact decide_eq_beq_bool _ _
    · rename_i A B hA hB
      cases h
      cases hv with
      | bin hva hvb happ =>
        have e1 := bvTerm_sound hρ ha a hA hva
        have e2 := bvTerm_sound hρ ha b hB hvb
        subst e1; subst e2
        simp [applyBin] at happ; subst happ
        simp only [BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVBinPred.eval, Value.bool.injEq]
        rw [Bool.eq_iff_iff]
        simp [BitVec.toNat_inj]
    · rename_i A B hA hB
      cases h
      cases hv with
      | bin hva hvb happ =>
        have e1 := bvTerm_sound hρ ha a hA hva
        have e2 := bvTerm_sound hρ ha b hB hvb
        subst e1; subst e2
        simp [applyBin, Ty.signed, Ty.width] at happ; subst happ
        rw [bvLt_sound]
    · rename_i A B hA hB
      cases h
      cases hv with
      | bin hva hvb happ =>
        have e1 := bvTerm_sound hρ ha a hA hva
        have e2 := bvTerm_sound hρ ha b hB hvb
        subst e1; subst e2
        simp [applyBin, Ty.signed, Ty.width] at happ; subst happ
        rw [bvLe_sound]
  | .var .., _, h, _, _, _ | .field .., _, h, _, _, _ | .int .., _, h, _, _, _ | .ctor .., _, h, _, _, _
  | .app .., _, h, _, _, _ | .match .., _, h, _, _, _ | .stop _, _, h, _, _, _ => by simp [bvForm] at h

theorem mapM_some_mem {α β : Type} {f : α → Option β} :
    ∀ {xs : List α} {ys : List β}, xs.mapM f = some ys → ∀ y ∈ ys, ∃ x ∈ xs, f x = some y
  | [], ys, h => by simp at h; subst h; intro y hy; cases hy
  | x :: xs, ys, h => by
    rw [List.mapM_cons] at h
    cases hy : f x with
    | none => simp [hy] at h
    | some y =>
    cases hys : xs.mapM f with
    | none => simp [hy, hys] at h
    | some ys' =>
    simp [hy, hys] at h; subst h
    intro z hz
    rcases List.mem_cons.mp hz with rfl | hz
    · exact ⟨x, List.mem_cons_self .., hy⟩
    · obtain ⟨x', hx', h'⟩ := mapM_some_mem hys z hz
      exact ⟨x', List.mem_cons_of_mem _ hx', h'⟩

theorem foldr_and_true {assign : BVExpr.Assignment} :
    ∀ {Ps : List BVLogicalExpr}, (∀ P ∈ Ps, P.eval assign = true) →
      BVLogicalExpr.eval assign (Ps.foldr (BoolExpr.gate .and) (BoolExpr.const true)) = true
  | [], _ => rfl
  | P :: Ps, h => by
    simp only [List.foldr_cons]
    have h1 := h P (List.mem_cons_self ..)
    have h2 := foldr_and_true (Ps := Ps) (fun Q hQ => h Q (List.mem_cons_of_mem _ hQ))
    simp only [BVLogicalExpr.eval, BoolExpr.eval, Gate.eval] at h1 h2 ⊢
    simp [h1, h2]

theorem le_foldr_max : ∀ {xs : List Nat} {i : Nat}, i ∈ xs → i ≤ xs.foldr max 0
  | [], _, h => by cases h
  | x :: xs, i, h => by
    simp only [List.foldr_cons]
    rcases List.mem_cons.mp h with rfl | h
    · exact Nat.le_max_left _ _
    · exact Nat.le_trans (le_foldr_max h) (Nat.le_max_right _ _)

theorem rule_bvDecide {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {ps : List Term} {Ps : List BVLogicalExpr} {goal : Term} {G : BVLogicalExpr} {cert : String}
    (hPs : ps.mapM (bvForm (paramCtx vars)) = some Ps) (hG : bvForm (paramCtx vars) goal = some G)
    (hcert : Reflect.verifyBVExpr (.not (bvImplies Ps G)) cert = true)
    (hps : ∀ p ∈ ps, Eval P I ρ [] p (.bool true)) (hdef : ∃ v, Eval P I ρ [] goal v) :
    Eval P I ρ [] goal (.bool true) := by
  let N := (namesOf vars).foldr max 0
  let assign : BVExpr.Assignment := chainArray (fun i => pack (ρ i)) 0 N
  have hok : AssignOk (paramCtx vars) ρ assign := by
    intro i ty hi
    have hmem : i ∈ namesOf vars := List.mem_map.mpr ⟨(i, ty), mem_of_lookup hi, rfl⟩
    exact chainArray_get _ N 0 i (Nat.zero_le _) (by simpa using le_foldr_max hmem)
  have hΓ := Env.typed_of_wellSorted hρ
  have hunsat := Reflect.unsat_of_verifyBVExpr_eq_true _ _ hcert assign
  have hF : (bvImplies Ps G).eval assign = true := by
    simp only [BVLogicalExpr.eval, BoolExpr.eval] at hunsat ⊢
    simpa using hunsat
  have hprem : BVLogicalExpr.eval assign (Ps.foldr (BoolExpr.gate .and) (BoolExpr.const true)) = true := by
    apply foldr_and_true
    intro Pf hP
    obtain ⟨p, hp, hpf⟩ := mapM_some_mem hPs Pf hP
    have := bvForm_sound (I := I) hΓ hok p hpf (hps p hp)
    simpa using this.symm
  have hgoal : G.eval assign = true := by
    simp only [bvImplies, BVLogicalExpr.eval, BoolExpr.eval, Gate.eval] at hF hprem ⊢
    rw [hprem] at hF
    simpa using hF
  obtain ⟨v, hv⟩ := hdef
  rw [bvForm_sound hΓ hok goal hG hv, hgoal] at hv
  exact hv

end EchoKernel
