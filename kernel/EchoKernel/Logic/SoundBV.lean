import EchoKernel.Logic.Lemmas

/-
the bit-vector rule is sound because the translation is: every term it reads evaluates, in Echo, to
what its bit-vector formula evaluates to under the assignment that packs the environment. Std's
`unsat_of_verifyBVExpr_eq_true` does the rest. a datatype value is packed as its constructor's index
-/

namespace EchoKernel
open Std.Tactic.BVDecide

variable {P : Program} {I : Interp}

def natOf : Value → Nat
  | .int n => n
  | .bool b => if b then 1 else 0
  | .data c _ => c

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

theorem ofNat_64_inj {a b : Nat} (ha : a < 2 ^ 64) (hb : b < 2 ^ 64) :
    BitVec.ofNat 64 a = BitVec.ofNat 64 b ↔ a = b := by
  constructor
  · intro h
    have := congrArg BitVec.toNat h
    simpa [BitVec.toNat_ofNat, Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb] using this
  · rintro rfl; rfl

-- an arm index past k never selects arm k
theorem ofNat_64_ne_of_lt {c k : Nat} (hc : c < 2 ^ 64) (hk : k < c) : BitVec.ofNat 64 c ≠ BitVec.ofNat 64 k :=
  fun h => by have := (ofNat_64_inj hc (by omega)).mp h; omega

theorem bvSelect_eval {w : Nat} (hw : w ≤ 64) (T : BVExpr 64) (k : Nat) (A B : BVExpr w)
    (assign : BVExpr.Assignment) :
    (bvSelect T k A B).eval assign =
      if T.eval assign = BitVec.ofNat 64 k then A.eval assign else B.eval assign := by
  have hneg : ∀ y : BitVec 64, ~~~y + 1 = -y := fun y => by rw [BitVec.neg_eq_not_add]; rfl
  have hm := BVLemmas.zero_mask (T.eval assign ^^^ BitVec.ofNat 64 k)
  simp only [bvSelect, bvZeroMask, BVExpr.eval_bin, BVExpr.eval_un, BVExpr.eval_extract,
    BVExpr.eval_const, BVBinOp.eval_xor, BVBinOp.eval_or, BVBinOp.eval_and, BVBinOp.eval_add,
    BVUnOp.eval_not, BVUnOp.eval_arithShiftRightConst]
  simp only [Nat.reduceSub] at hm
  rw [hneg, hm]
  by_cases h : T.eval assign = BitVec.ofNat 64 k
  · simp only [h, BitVec.xor_self, ite_true]
    have : BitVec.extractLsb' 0 w (BitVec.allOnes 64) = BitVec.allOnes w := by
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      simp only [BitVec.getLsbD_extractLsb', BitVec.getLsbD_allOnes]; simp; omega
    rw [this]; simp
  · have hx : (T.eval assign ^^^ BitVec.ofNat 64 k) ≠ 0#64 := by
      intro h'; exact h (BitVec.xor_eq_zero_iff.mp h')
    simp only [hx, h, ite_false]
    simp

theorem allHaveTy_nil {vs : List Value} (h : Value.allHaveTy P vs [] = true) : vs = [] := by
  cases vs with
  | nil => rfl
  | cons v vs => simp [Value.allHaveTy] at h

theorem payloadFree_ctor {d c : Nat} {tys : List Ty} (hp : payloadFree P d = true)
    (hc : P.ctorFields? d c = some tys) : tys = [] ∧ c < 2 ^ 64 := by
  unfold payloadFree at hp
  cases hD : P.datatypes[d]? with
  | none => simp [hD] at hp
  | some D =>
    simp only [hD, Bool.and_eq_true, decide_eq_true_eq, List.all_eq_true] at hp
    obtain ⟨hlen, hall⟩ := hp
    cases hC : D.ctors[c]? with
    | none => simp [Program.ctorFields?, hD, hC] at hc
    | some C =>
      simp [Program.ctorFields?, hD, hC] at hc
      have hlt : c < D.ctors.length := (List.getElem?_eq_some_iff.mp hC).1
      have hempty := hall C (List.mem_of_getElem? hC)
      refine ⟨?_, by omega⟩
      rw [← hc]
      simpa using hempty

-- a tag is the index of the constructor the value was made with, and where no constructor holds a
-- field, the index is the whole value
theorem bvTag_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
    (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) :
    ∀ {d : Nat} {t : Term} {T : BVExpr 64}, bvTag Γ d t = some T →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v →
        ∃ c fs, v = .data c fs ∧ T.eval assign = BitVec.ofNat 64 c ∧
          (payloadFree P d = true → fs = [] ∧ c < 2 ^ 64)
  | d, .var i ty, T, h, stk, v, hv => by
    cases ty <;> simp only [bvTag] at h <;> try contradiction
    rename_i d'
    split at h
    · rename_i hc
      obtain ⟨rfl, hΓ⟩ := hc
      cases h
      cases hv
      have hty := hρ i _ hΓ
      cases hvi : ρ i <;> rw [hvi] at hty <;> simp only [Value.hasTy] at hty <;> try contradiction
      rename_i c fs
      have hg : BVExpr.Assignment.get assign i = pack (.data c fs) := by rw [← hvi]; exact ha i _ hΓ
      refine ⟨c, fs, rfl, ?_, ?_⟩
      · simp only [BVExpr.eval_var]
        generalize BVExpr.Assignment.get assign i = p at hg ⊢
        subst hg
        simp [pack, natOf]
      · intro hp
        split at hty
        · rename_i tys htys
          obtain ⟨rfl, hlt⟩ := payloadFree_ctor hp htys
          exact ⟨allHaveTy_nil hty, hlt⟩
        · contradiction
    · cases h
  | d, .ctor d' c args, T, h, stk, v, hv => by
    cases args with
    | cons a args => simp [bvTag] at h
    | nil =>
      simp only [bvTag] at h
      split at h
      · rename_i hc
        cases h
        cases hv with
        | ctor hvs =>
          cases hvs
          exact ⟨c, [], rfl, by simp, fun _ => ⟨rfl, hc.2⟩⟩
      · cases h
  | _, .field .., _, h, _, _, _ | _, .int .., _, h, _, _, _ | _, .bool _, _, h, _, _, _
  | _, .app .., _, h, _, _, _ | _, .match .., _, h, _, _, _ | _, .ite .., _, h, _, _, _
  | _, .un .., _, h, _, _, _ | _, .bin .., _, h, _, _, _ | _, .stop _, _, h, _, _, _ => by
    simp [bvTag] at h

mutual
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
    | .match ty s arms, w, A, h, stk, v, hv => by
      cases ty <;> simp only [bvTerm] at h <;> try contradiction
      split at h
      · rename_i hc
        obtain ⟨rfl, hw, hn⟩ := hc
        split at h
        · rename_i d _
          split at h
          · rename_i T hT
            cases hv with
            | matchArm hs harm hva =>
              obtain ⟨c, fs, heq, hTe, _⟩ := bvTag_sound hρ ha hT hs
              cases heq
              have hlt := (List.getElem?_eq_some_iff.mp harm).1
              exact bvArms_sound hρ ha hw arms h harm (by omega) (by omega) hTe hva
          · cases h
        · cases h
      · cases h
    | .field .., _, _, h, _, _, _ | .bool _, _, _, h, _, _, _ | .ctor .., _, _, h, _, _, _
    | .app .., _, _, h, _, _, _ | .ite .., _, _, h, _, _, _
    | .stop _, _, _, h, _, _, _ => by simp [bvTerm] at h

  -- the arm the index chooses is the one evaluation took
  theorem bvArms_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
      (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) {w : Nat} (hw : w ≤ 64) {T : BVExpr 64} :
      ∀ (arms : List Term) {k : Nat} {A : BVExpr w}, bvArms Γ w T k arms = some A →
        ∀ {j : Nat} {arm : Term} {c : Nat}, arms[j]? = some arm → c = k + j → c < 2 ^ 64 →
          T.eval assign = BitVec.ofNat 64 c →
          ∀ {stk : Stack} {v : Value}, Eval P I ρ stk arm v → v = .int (A.eval assign).toNat
    | [], k, A, h, _, _, _, _, _, _, _, _, _, _ => by simp [bvArms] at h
    | [a], k, A, h, j, arm, c, hj, hc, hlt, hT, stk, v, hv => by
      simp only [bvArms] at h
      cases j with
      | zero => simp at hj; subst hj; exact bvTerm_sound hρ ha _ h hv
      | succ j => simp at hj
    | a :: b :: rest, k, A, h, j, arm, c, hj, hc, hlt, hT, stk, v, hv => by
      simp only [bvArms] at h
      split at h
      · rename_i A' B hA hB
        cases h
        rw [bvSelect_eval hw]
        cases j with
        | zero =>
          simp at hj; subst hj
          have hck : c = k := by omega
          subst hck
          rw [if_pos hT]; exact bvTerm_sound hρ ha _ hA hv
        | succ j =>
          have hne : T.eval assign ≠ BitVec.ofNat 64 k := hT ▸ ofNat_64_ne_of_lt hlt (by omega)
          rw [if_neg hne]
          exact bvArms_sound hρ ha hw (b :: rest) hB (j := j) (by simpa using hj) (by omega) hlt hT hv
      · cases h
end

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

-- a truth packed as 0 or 1 reads back as its lowest bit
theorem bvBool_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment} {i : Nat}
    (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) (hΓ : Γ i = some .bool) :
    ρ i = .bool ((bvBool i).eval assign) := by
  have hty := hρ i _ hΓ
  cases hvi : ρ i <;> rw [hvi] at hty <;> simp [Value.hasTy] at hty
  rename_i b
  have hg : BVExpr.Assignment.get assign i = pack (.bool b) := by rw [← hvi]; exact ha i _ hΓ
  simp only [bvBool, BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVExpr.eval_var]
  generalize BVExpr.Assignment.get assign i = p at hg ⊢
  subst hg
  cases b <;> rfl

mutual
  theorem bvForm_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
      (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) :
      ∀ (t : Term) {F : BVLogicalExpr}, bvForm P Γ t = some F →
        ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v → v = .bool (F.eval assign)
    | .bool b, F, h, stk, v, hv => by
      simp only [bvForm, Option.some.injEq] at h; subst h; cases hv; rfl
    | .un op ty aty p, F, h, stk, v, hv => by
      cases op <;> cases ty <;> cases aty <;> simp only [bvForm] at h <;> try contradiction
      cases hP : bvForm P Γ p <;> rw [hP] at h <;> simp at h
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
        | iteTrue hc hb | iteFalse hc hb =>
          have ec := bvForm_sound hρ ha c hC hc
          first | rw [bvForm_sound hρ ha t hT hb] | rw [bvForm_sound hρ ha e hE hb]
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
      · -- two values whose constructors hold nothing are equal exactly where their indices are
        rename_i d hpf
        split at h
        · rename_i A B hA hB
          cases h
          cases hv with
          | bin hva hvb happ =>
            obtain ⟨ca, fa, rfl, hTa, hpa⟩ := bvTag_sound hρ ha hA hva
            obtain ⟨cb, fb, rfl, hTb, hpb⟩ := bvTag_sound hρ ha hB hvb
            obtain ⟨rfl, hla⟩ := hpa hpf
            obtain ⟨rfl, hlb⟩ := hpb hpf
            simp only [applyBin, Option.some.injEq] at happ; subst happ
            simp only [BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVBinPred.eval, hTa, hTb,
              Value.bool.injEq]
            by_cases hc : ca = cb
            · subst hc; simp
            · have hne : BitVec.ofNat 64 ca ≠ BitVec.ofNat 64 cb := fun h' => hc ((ofNat_64_inj hla hlb).mp h')
              simp [hc, hne]
        · cases h
      -- `<` and `<=`
      all_goals
        rename_i A B hA hB
        cases h
        cases hv with
        | bin hva hvb happ =>
          have e1 := bvTerm_sound hρ ha a hA hva
          have e2 := bvTerm_sound hρ ha b hB hvb
          subst e1; subst e2
          simp [applyBin, Ty.signed, Ty.width] at happ; subst happ
          first | rw [bvLt_sound] | rw [bvLe_sound]
    | .match ty s arms, F, h, stk, v, hv => by
      cases ty <;> simp only [bvForm] at h <;> try contradiction
      split at h
      · rename_i hn
        split at h
        · rename_i d _
          split at h
          · rename_i T hT
            cases hv with
            | matchArm hs harm hva =>
              obtain ⟨c, fs, heq, hTe, _⟩ := bvTag_sound hρ ha hT hs
              cases heq
              have hlt := (List.getElem?_eq_some_iff.mp harm).1
              exact bvFormArms_sound hρ ha arms h harm (by omega) (by omega) hTe hva
          · cases h
        · cases h
      · cases h
    | .var i ty, F, h, stk, v, hv => by
      cases ty <;> simp only [bvForm] at h <;> try contradiction
      split at h
      · rename_i hΓ
        cases h
        cases hv
        exact bvBool_sound hρ ha hΓ
      · cases h
    | .field .., _, h, _, _, _ | .int .., _, h, _, _, _ | .ctor .., _, h, _, _, _
    | .app .., _, h, _, _, _ | .stop _, _, h, _, _, _ => by simp [bvForm] at h

  -- the arm the index chooses is the one evaluation took
  theorem bvFormArms_sound {Γ : Ctx} {ρ : Env} {assign : BVExpr.Assignment}
      (hρ : Env.typed P Γ ρ) (ha : AssignOk Γ ρ assign) {T : BVExpr 64} :
      ∀ (arms : List Term) {k : Nat} {F : BVLogicalExpr}, bvFormArms P Γ T k arms = some F →
        ∀ {j : Nat} {arm : Term} {c : Nat}, arms[j]? = some arm → c = k + j → c < 2 ^ 64 →
          T.eval assign = BitVec.ofNat 64 c →
          ∀ {stk : Stack} {v : Value}, Eval P I ρ stk arm v → v = .bool (F.eval assign)
    | [], k, F, h, _, _, _, _, _, _, _, _, _, _ => by simp [bvFormArms] at h
    | [a], k, F, h, j, arm, c, hj, hc, hlt, hT, stk, v, hv => by
      simp only [bvFormArms] at h
      cases j with
      | zero => simp at hj; subst hj; exact bvForm_sound hρ ha _ h hv
      | succ j => simp at hj
    | a :: b :: rest, k, F, h, j, arm, c, hj, hc, hlt, hT, stk, v, hv => by
      simp only [bvFormArms] at h
      split at h
      · rename_i A' B hA hB
        cases h
        cases j with
        | zero =>
          simp at hj; subst hj
          have hck : c = k := by omega
          subst hck
          rw [bvForm_sound hρ ha _ hA hv]
          simp [BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVBinPred.eval, hT]
        | succ j =>
          have hne : T.eval assign ≠ BitVec.ofNat 64 k := hT ▸ ofNat_64_ne_of_lt hlt (by omega)
          rw [bvFormArms_sound hρ ha (b :: rest) hB (j := j) (by simpa using hj) (by omega) hlt hT hv]
          simp [BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVBinPred.eval, hne]
      · cases h
end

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

theorem lookup_some_of_mem {vars : List (Nat × Ty)} {i : Nat} {ty : Ty} (h : (i, ty) ∈ vars) :
    ∃ ty', vars.lookup i = some ty' :=
  Option.isSome_iff_exists.mp (List.lookup_isSome_iff.mpr ⟨(i, ty), h, by simp⟩)

-- an index read off a well-sorted value is below its datatype's constructor count
theorem bvRanges_hold {vars : List (Nat × Ty)} {ρ : Env} {assign : BVExpr.Assignment}
    (hρ : Env.wellSorted P ρ vars) (ha : AssignOk (paramCtx vars) ρ assign) :
    ∀ R ∈ bvRanges P vars, R.eval assign = true := by
  intro R hR
  simp only [bvRanges, List.mem_filterMap] at hR
  obtain ⟨⟨i, ty⟩, hmem, hf⟩ := hR
  cases ty with
  | bool => simp at hf
  | int _ _ => simp at hf
  | data d =>
    simp only at hf
    cases hD : P.datatypes[d]? with
    | none => simp [hD] at hf
    | some D =>
      simp only [hD] at hf
      split at hf
      · rename_i hn
        cases hf
        have hty := hρ (i, .data d) hmem
        obtain ⟨ty', hl⟩ := lookup_some_of_mem hmem
        have hg := ha i ty' hl
        cases hvi : ρ i <;> rw [hvi] at hty <;> simp only [Value.hasTy] at hty <;> try contradiction
        rename_i c fs
        split at hty
        · rename_i tys htys
          have hlt := ctor_lt_of_ctorFields hD htys
          rw [hvi] at hg
          simp only [BVLogicalExpr.eval, BoolExpr.eval, BVPred.eval, BVBinPred.eval, BVExpr.eval_var,
            BVExpr.eval_const]
          generalize BVExpr.Assignment.get assign i = p at hg ⊢
          subst hg
          simp only [pack, natOf, BitVec.ult, BitVec.toNat_ofNat, decide_eq_true_eq]
          simp [Nat.mod_eq_of_lt (Nat.lt_trans hlt hn), Nat.mod_eq_of_lt hn, hlt]
        · contradiction
      · cases hf

theorem rule_bvDecide {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {ps : List Term} {Ps : List BVLogicalExpr} {goal : Term} {G : BVLogicalExpr} {cert : String}
    (hPs : ps.mapM (bvForm P (paramCtx vars)) = some Ps) (hG : bvForm P (paramCtx vars) goal = some G)
    (hcert : Reflect.verifyBVExpr (bvQuery P vars Ps G) cert = true)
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
  unfold bvQuery at hunsat
  have hF : (bvImplies (bvRanges P vars ++ Ps) G).eval assign = true := by
    simp only [BVLogicalExpr.eval, BoolExpr.eval] at hunsat ⊢
    simpa using hunsat
  have hprem : BVLogicalExpr.eval assign
      ((bvRanges P vars ++ Ps).foldr (BoolExpr.gate .and) (BoolExpr.const true)) = true := by
    apply foldr_and_true
    intro Pf hP
    rcases List.mem_append.mp hP with hR | hP
    · exact bvRanges_hold hρ hok Pf hR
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
