import EchoKernel.Logic.Linear
import EchoKernel.Logic.Lemmas
import EchoKernel.Logic.SoundBVAtoms

/-
the linear rule is sound because a value is its integer reading modulo 2^w (`linTerm_cong`), and a
reading shown inside `[0, 2^w)` is the value itself (`eq_of_cong`). every fact the checker keeps
on the branch that holds then holds of the values, by induction over the certificate, and a
combination of facts that hold holds
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

-- `x` and `y` agree modulo `M`
def Cong (M x y : Int) : Prop := M ∣ x - y

theorem Cong.refl (M x : Int) : Cong M x x := by simp [Cong]

theorem Cong.add {M a b c d : Int} (h1 : Cong M a b) (h2 : Cong M c d) : Cong M (a + c) (b + d) := by
  have := Int.dvd_add h1 h2
  unfold Cong; rwa [show a + c - (b + d) = a - b + (c - d) by omega]

theorem Cong.sub {M a b c d : Int} (h1 : Cong M a b) (h2 : Cong M c d) : Cong M (a - c) (b - d) := by
  have := Int.dvd_sub h1 h2
  unfold Cong; rwa [show a - c - (b - d) = a - b - (c - d) by omega]

theorem Cong.mul_left {M a b : Int} (c : Int) (h : Cong M a b) : Cong M (c * a) (c * b) := by
  obtain ⟨k, hk⟩ := h
  exact ⟨c * k, by rw [show c * a - c * b = c * (a - b) by rw [Int.mul_sub], hk, Int.mul_left_comm]⟩

theorem Cong.trans {M a b c : Int} (h1 : Cong M a b) (h2 : Cong M b c) : Cong M a c := by
  have := Int.dvd_add h1 h2
  unfold Cong; rwa [show a - b + (b - c) = a - c by omega] at this

theorem Cong.symm {M a b : Int} (h : Cong M a b) : Cong M b a := by
  unfold Cong at *; rw [show b - a = -(a - b) by omega]; exact Int.dvd_neg.mpr h

theorem Cong.emod (M a : Int) : Cong M (a % M) a := by
  unfold Cong; rw [Int.emod_def]; exact ⟨-(a / M), by rw [Int.mul_neg]; omega⟩

theorem Cong.add_self (M a : Int) : Cong M (M + a) a := by
  unfold Cong; exact ⟨1, by omega⟩

-- two values inside `[0, M)` that agree modulo `M` are one value
theorem eq_of_cong {M a b : Int} (h : Cong M a b) (ha0 : 0 ≤ a) (haM : a < M) (hb0 : 0 ≤ b) (hbM : b < M) :
    a = b := by
  have h1 : (a - b) % M = 0 := Int.emod_eq_zero_of_dvd h
  have h2 : a % M = b % M := Int.emod_eq_emod_iff_emod_sub_eq_zero.mpr h1
  rwa [Int.emod_eq_of_lt ha0 haM, Int.emod_eq_of_lt hb0 hbM] at h2

-- the modulus of width `w`, as an integer
abbrev modOf (w : Nat) : Int := ((2 ^ w : Nat) : Int)

theorem two_pow_pos (w : Nat) : 0 < 2 ^ w := by have := @Nat.one_le_two_pow w; omega

theorem cong_natMod (m n : Nat) : Cong m ((n % m : Nat) : Int) (n : Int) := by
  rw [Int.natCast_emod]; exact Cong.emod _ _

theorem cong_add_nat (m a b : Nat) : Cong m (((a % m + b % m) % m : Nat) : Int) ((a : Int) + b) := by
  refine (cong_natMod m _).trans ?_
  rw [Int.natCast_add]; exact (cong_natMod m a).add (cong_natMod m b)

theorem cong_sub_nat (m a b : Nat) (hm : 0 < m) : Cong m (((m - b % m + a % m) % m : Nat) : Int) ((a : Int) - b) := by
  refine (cong_natMod m _).trans ?_
  have hb : b % m ≤ m := Nat.le_of_lt (Nat.mod_lt _ hm)
  rw [Int.natCast_add, Int.ofNat_sub hb]
  have := ((Cong.refl (m : Int) (m : Int)).sub (cong_natMod m b)).add (cong_natMod m a)
  refine this.trans ?_
  unfold Cong; exact ⟨1, by omega⟩

theorem cong_mul_nat (m a b : Nat) : Cong m (((a % m * (b % m)) % m : Nat) : Int) ((a : Int) * b) := by
  refine (cong_natMod m _).trans ?_
  rw [Int.natCast_mul]
  have e1 := (cong_natMod m b).mul_left (((a % m : Nat) : Int))
  have e2 := (cong_natMod m a).mul_left (b : Int)
  rw [Int.mul_comm (b : Int), Int.mul_comm (b : Int)] at e2
  exact e1.trans e2

theorem cong_neg_nat (m a : Nat) (hm : 0 < m) : Cong m (((m - a % m) % m : Nat) : Int) (-(a : Int)) := by
  refine (cong_natMod m _).trans ?_
  have ha : a % m ≤ m := Nat.le_of_lt (Nat.mod_lt _ hm)
  rw [Int.ofNat_sub ha]
  have := (Cong.refl (m : Int) (m : Int)).sub (cong_natMod m a)
  refine this.trans ?_
  unfold Cong; exact ⟨1, by omega⟩

theorem bits_add_cong (w a b : Nat) : Cong (modOf w) (Bits.add w a b : Nat) ((a : Int) + b) := by
  simp only [Bits.add, Bits.bv, BitVec.toNat_add, BitVec.toNat_ofNat]
  exact cong_add_nat _ a b

theorem bits_sub_cong (w a b : Nat) : Cong (modOf w) (Bits.sub w a b : Nat) ((a : Int) - b) := by
  simp only [Bits.sub, Bits.bv, BitVec.toNat_sub, BitVec.toNat_ofNat]
  exact cong_sub_nat _ a b (two_pow_pos w)

theorem bits_mul_cong (w a b : Nat) : Cong (modOf w) (Bits.mul w a b : Nat) ((a : Int) * b) := by
  simp only [Bits.mul, Bits.bv, BitVec.toNat_mul, BitVec.toNat_ofNat]
  exact cong_mul_nat _ a b

theorem bits_neg_cong (w a : Nat) : Cong (modOf w) (Bits.neg w a : Nat) (-(a : Int)) := by
  simp only [Bits.neg, Bits.bv, BitVec.toNat_neg, BitVec.toNat_ofNat]
  exact cong_neg_nat _ a (two_pow_pos w)

/- the linear forms -/

theorem dot_addCoefs : ∀ (vs a b : List Int), dot vs (addCoefs a b) = dot vs a + dot vs b
  | [], a, b => by cases a <;> cases b <;> simp [dot, addCoefs]
  | v :: vs, [], b => by cases b <;> simp [dot, addCoefs]
  | v :: vs, x :: xs, [] => by simp [dot, addCoefs]
  | v :: vs, x :: xs, y :: ys => by
    simp only [addCoefs, dot, dot_addCoefs vs xs ys, Int.mul_add]; omega

theorem dot_map_mul (c : Int) : ∀ (vs a : List Int), dot vs (a.map (c * ·)) = c * dot vs a
  | [], a => by cases a <;> simp [dot]
  | v :: vs, [] => by simp [dot]
  | v :: vs, x :: xs => by
    simp only [List.map_cons, dot, dot_map_mul c vs xs, Int.mul_add]
    rw [Int.mul_left_comm]

theorem dot_nil_right : ∀ (vs : List Int), dot vs [] = 0
  | [] => rfl
  | _ :: _ => rfl

theorem dot_zeros : ∀ (vs xs : List Int), xs.all (· == 0) = true → dot vs xs = 0
  | [], _, _ => by simp [dot]
  | v :: vs, [], _ => rfl
  | v :: vs, x :: xs, h => by
    simp only [List.all_cons, Bool.and_eq_true, beq_iff_eq] at h
    simp [dot, h.1, dot_zeros vs xs h.2]

theorem dot_coefsEq : ∀ (vs a b : List Int), coefsEq a b = true → dot vs a = dot vs b
  | vs, [], b, h => by simp only [coefsEq] at h; rw [dot_nil_right, dot_zeros vs b h]
  | vs, x :: xs, [], h => by
    simp only [coefsEq, Bool.and_eq_true, beq_iff_eq] at h
    rw [dot_nil_right]
    cases vs with
    | nil => rfl
    | cons v vs => simp only [dot, h.1, Int.mul_zero, Int.zero_add]; rw [dot_coefsEq vs xs [] h.2, dot_nil_right]
  | [], x :: xs, y :: ys, _ => rfl
  | v :: vs, x :: xs, y :: ys, h => by
    simp only [coefsEq, Bool.and_eq_true, beq_iff_eq] at h
    simp only [dot, h.1, dot_coefsEq vs xs ys h.2]

theorem dot_unit : ∀ (vs : List Int) (j : Nat) (x : Int), vs[j]? = some x → dot vs (List.replicate j 0 ++ [1]) = x
  | [], _, _, h => by simp at h
  | v :: vs, 0, x, h => by simp at h; subst h; simp [dot, dot_nil_right]
  | v :: vs, j + 1, x, h => by
    simp at h
    simp only [List.replicate_succ, List.cons_append, dot, Int.mul_zero, Int.zero_add]
    exact dot_unit vs j x h

theorem Lin.eval_add (vs : List Int) (a b : Lin) : (a.add b).eval vs = a.eval vs + b.eval vs := by
  simp only [Lin.eval, Lin.add, dot_addCoefs]; omega

theorem Lin.eval_scale (vs : List Int) (c : Int) (a : Lin) : (a.scale c).eval vs = c * a.eval vs := by
  simp only [Lin.eval, Lin.scale, dot_map_mul, Int.mul_add]

theorem Lin.eval_lit (vs : List Int) (n : Int) : (Lin.lit n).eval vs = n := by
  simp [Lin.eval, Lin.lit, dot_nil_right]

theorem Lin.eval_sub (vs : List Int) (a b : Lin) : (a.sub b).eval vs = a.eval vs - b.eval vs := by
  simp only [Lin.sub, Lin.eval_add, Lin.eval_scale]; omega

theorem Lin.eval_top (vs : List Int) (w : Nat) : (Lin.top w).eval vs = -(modOf w - 1) := by
  simp only [Lin.top, Lin.eval_lit, modOf, Int.ofNat_sub (two_pow_pos w)]; simp

-- facts that hold: each `L ≤ 0`
def Holds (vs : List Int) (K : List Lin) : Prop := ∀ L ∈ K, L.eval vs ≤ 0

theorem combine_nonpos (vs : List Int) : ∀ (K : List Lin) (ls : List Nat), Holds vs K → (combine K ls).eval vs ≤ 0
  | [], _, _ => by simp [combine, Lin.eval_lit]
  | _ :: _, [], _ => by simp [combine, Lin.eval_lit]
  | k :: ks, l :: ls, h => by
    simp only [combine, Lin.eval_add, Lin.eval_scale]
    have hk := h k (List.mem_cons_self ..)
    have hr := combine_nonpos vs ks ls (fun L hL => h L (List.mem_cons_of_mem _ hL))
    have : (l : Int) * k.eval vs ≤ 0 := Int.mul_nonpos_of_nonneg_of_nonpos (Int.natCast_nonneg _) hk
    omega

theorem derives_sound {vs : List Int} {K : List Lin} {ls : List Nat} {mu : Nat} {T : Lin}
    (hK : Holds vs K) (h : derives K ls mu T = true) : T.eval vs ≤ 0 := by
  simp only [derives, Bool.and_eq_true, decide_eq_true_eq] at h
  obtain ⟨hc, hk⟩ := h
  have hC := combine_nonpos vs K ls hK
  have hd := dot_coefsEq vs _ _ hc
  simp only [Lin.scale, dot_map_mul] at hd
  simp only [Lin.eval] at hC ⊢
  rw [hd] at hC
  -- μ·(dot T) + C.const ≤ 0 and μ·c_T - μ + 1 ≤ C.const, so μ·eval T ≤ μ - 1
  have hmul : (mu : Int) * (dot vs T.coefs + T.const) ≤ mu - 1 := by rw [Int.mul_add]; omega
  by_cases hm : mu = 0
  · subst hm; simp at hmul
  · have hpos : (1 : Int) ≤ mu := by omega
    by_cases hT : dot vs T.coefs + T.const ≤ 0
    · exact hT
    · have h1 : (1 : Int) ≤ dot vs T.coefs + T.const := by omega
      have := Int.mul_le_mul_of_nonneg_left h1 (by omega : (0 : Int) ≤ mu)
      omega

theorem linRefutes_sound {vs : List Int} {K : List Lin} {ls : List Nat}
    (hK : Holds vs K) (h : linRefutes K ls = true) : False := by
  simp only [linRefutes, Bool.and_eq_true, decide_eq_true_eq] at h
  have hC := combine_nonpos vs K ls hK
  have hd := dot_coefsEq vs _ _ h.1
  simp only [Lin.eval, dot_nil_right] at hC hd
  omega

theorem sideOk_sound {vs : List Int} {K : List Lin} {w : Nat} {A : Lin} {s : LinSide}
    (hK : Holds vs K) (h : sideOk K w A s = true) : 0 ≤ A.eval vs ∧ A.eval vs < modOf w := by
  simp only [sideOk, Bool.and_eq_true] at h
  have h1 := derives_sound hK h.1
  have h2 := derives_sound hK h.2
  rw [Lin.eval_scale] at h1
  rw [Lin.eval_add, Lin.eval_top] at h2
  omega

/- reading a term -/

def intOf : Value → Int
  | .int n => n
  | _ => 0

theorem varIndex_get : ∀ {xs : List Nat} {i j : Nat}, varIndex xs i = some j → xs[j]? = some i
  | [], _, _, h => by simp [varIndex] at h
  | x :: xs, i, j, h => by
    simp only [varIndex] at h
    split at h
    · rename_i hx; cases h; simp [hx]
    · cases hj : varIndex xs i with
      | none => simp [hj] at h
      | some j' => simp [hj] at h; subst h; simpa using varIndex_get hj

-- a value of an integer sort is a pattern below 2^w
theorem int_of_hasTy {v : Value} {w : Nat} {s : Bool} (h : Value.hasTy P v (.int w s) = true) :
    ∃ n, v = .int n ∧ n < 2 ^ w := by
  cases v <;> simp [Value.hasTy] at h
  exact ⟨_, rfl, h⟩

theorem bits_lt {w : Nat} (x : BitVec w) : x.toNat < 2 ^ w := x.isLt

theorem linTerm_cong {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} :
    ∀ (w : Nat) (t : Term) (L : Lin), linTerm Γ xs w t = some L →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v →
        ∃ n, v = .int n ∧ n < 2 ^ w ∧ Cong (modOf w) n (L.eval (xs.map fun i => intOf (ρ i)))
  | w, .var i ty, L, h, stk, v, hv => by
    cases ty <;> simp only [linTerm] at h <;> try contradiction
    rename_i w' s
    split at h
    · rename_i hc
      obtain ⟨hΓ, rfl⟩ := hc
      cases hj : varIndex xs i with
      | none => simp [hj] at h
      | some j =>
        simp [hj] at h; subst h
        cases hv
        obtain ⟨n, hn, hlt⟩ := int_of_hasTy (hρ i _ hΓ)
        refine ⟨n, hn, hlt, ?_⟩
        have hx : (xs.map fun i => intOf (ρ i))[j]? = some (n : Int) := by
          rw [List.getElem?_map, varIndex_get hj]; simp [hn, intOf]
        simp only [Lin.unit, Lin.eval, dot_unit _ j _ hx, Int.add_zero]
        exact Cong.refl _ _
    · cases h
  | w, .int ty n0, L, h, stk, v, hv => by
    cases ty <;> simp only [linTerm] at h <;> try contradiction
    split at h
    · rename_i hw; subst hw; cases h; cases hv
      refine ⟨_, rfl, Nat.mod_lt _ (two_pow_pos _), ?_⟩
      simp only [Lin.eval_lit, Ty.width]; exact Cong.refl _ _
    · cases h
  | w, .bin op ty aty a b, L, h, stk, v, hv => by
    cases ty <;> cases aty <;> simp only [linTerm] at h <;> try contradiction
    split at h
    · rename_i hc
      obtain ⟨rfl, rfl⟩ := hc
      cases hv with
      | bin hva hvb happ =>
      cases op <;> simp only at h <;> try contradiction
      · -- add
        split at h
        · rename_i A B hA hB
          cases h
          obtain ⟨na, rfl, -, ca⟩ := linTerm_cong hρ _ a A hA hva
          obtain ⟨nb, rfl, -, cb⟩ := linTerm_cong hρ _ b B hB hvb
          simp only [applyBin, Ty.width, Option.some.injEq] at happ
          subst happ
          exact ⟨_, rfl, by simp only [Bits.add]; exact bits_lt _,
            (bits_add_cong _ na nb).trans (by rw [Lin.eval_add]; exact ca.add cb)⟩
        · cases h
      · -- sub
        split at h
        · rename_i A B hA hB
          cases h
          obtain ⟨na, rfl, -, ca⟩ := linTerm_cong hρ _ a A hA hva
          obtain ⟨nb, rfl, -, cb⟩ := linTerm_cong hρ _ b B hB hvb
          simp only [applyBin, Ty.width, Option.some.injEq] at happ
          subst happ
          exact ⟨_, rfl, by simp only [Bits.sub]; exact bits_lt _,
            (bits_sub_cong _ na nb).trans (by rw [Lin.eval_sub]; exact ca.sub cb)⟩
        · cases h
      · -- mul, by a literal on either side
        split at h
        · split at h
          · rename_i hw3
            subst hw3
            obtain ⟨B, hB, rfl⟩ := Option.map_eq_some_iff.mp h
            cases hva
            obtain ⟨nb, rfl, -, cb⟩ := linTerm_cong hρ _ b B hB hvb
            simp only [applyBin, Ty.width, Option.some.injEq] at happ
            subst happ
            refine ⟨_, rfl, by simp only [Bits.mul]; exact bits_lt _, (bits_mul_cong _ _ nb).trans ?_⟩
            rw [Lin.eval_scale]; exact cb.mul_left _
          · cases h
        · split at h
          · rename_i hw3
            subst hw3
            obtain ⟨A, hA, rfl⟩ := Option.map_eq_some_iff.mp h
            cases hvb
            obtain ⟨na, rfl, -, ca⟩ := linTerm_cong hρ _ a A hA hva
            simp only [applyBin, Ty.width, Option.some.injEq] at happ
            subst happ
            refine ⟨_, rfl, by simp only [Bits.mul]; exact bits_lt _, (bits_mul_cong _ na _).trans ?_⟩
            rw [Lin.eval_scale, Int.mul_comm]; exact ca.mul_left _
          · cases h
        · cases h
    · cases h
  | w, .un op ty aty a, L, h, stk, v, hv => by
    cases op <;> cases ty <;> cases aty <;> simp only [linTerm] at h <;> try contradiction
    split at h
    · rename_i hc
      obtain ⟨rfl, rfl⟩ := hc
      obtain ⟨A, hA, rfl⟩ := Option.map_eq_some_iff.mp h
      cases hv with
      | un hva happ =>
      obtain ⟨na, rfl, -, ca⟩ := linTerm_cong hρ _ a A hA hva
      simp only [applyUn, Ty.width, Option.some.injEq] at happ
      subst happ
      refine ⟨_, rfl, by simp only [Bits.neg]; exact bits_lt _, (bits_neg_cong _ na).trans ?_⟩
      rw [Lin.eval_scale]
      have := ca.mul_left (-1)
      simpa using this
    · cases h
  | w, .field .., _, h, _, _, _ | w, .bool _, _, h, _, _, _ | w, .ctor .., _, h, _, _, _
  | w, .app .., _, h, _, _, _ | w, .match .., _, h, _, _, _ | w, .ite .., _, h, _, _, _
  | w, .stop _, _, h, _, _, _ => by simp [linTerm] at h

/- comparisons -/

-- a reading shown inside the sort is the value itself
theorem eq_of_range {w n : Nat} {x : Int} (hc : Cong (modOf w) n x) (hn : n < 2 ^ w) (h0 : 0 ≤ x) (h1 : x < modOf w) :
    (n : Int) = x :=
  eq_of_cong hc (Int.natCast_nonneg _) (by simp only [modOf]; omega) h0 h1

def relInt : Rel → Int → Int → Bool
  | .le, x, y => decide (x ≤ y)
  | .lt, x, y => decide (x < y)
  | .eq, x, y => decide (x = y)

theorem linRel_eval {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {pos : Bool} {p : Term} {c : Cmp}
    (h : linRel Γ xs pos p = some c) {stk : Stack} {v : Value} (hv : Eval P I ρ stk p v) :
    ∃ na nb : Nat, na < 2 ^ c.w ∧ nb < 2 ^ c.w ∧
      Cong (modOf c.w) na (c.a.eval (xs.map fun i => intOf (ρ i))) ∧
      Cong (modOf c.w) nb (c.b.eval (xs.map fun i => intOf (ρ i))) ∧
      v = .bool (relInt c.rel na nb) ∧ c.pos = pos := by
  unfold linRel at h
  split at h
  · rename_i op w a b
    split at h
    · rename_i rel A B hrel hA hB
      cases h
      cases hv with
      | bin hva hvb happ =>
      obtain ⟨na, rfl, hna, ca⟩ := linTerm_cong hρ _ a A hA hva
      obtain ⟨nb, rfl, hnb, cb⟩ := linTerm_cong hρ _ b B hB hvb
      refine ⟨na, nb, hna, hnb, ca, cb, ?_, rfl⟩
      cases op <;> simp [relOf] at hrel <;> subst hrel <;> simp only [applyBin, Ty.width, Ty.signed, Option.some.injEq] at happ <;>
        subst happ <;> simp only [Bits.le, Bits.lt, Bits.bv, relInt, BitVec.ule_eq_decide, BitVec.ult_eq_decide,
          BitVec.toNat_ofNat, Nat.mod_eq_of_lt hna, Nat.mod_eq_of_lt hnb, Value.bool.injEq]
      all_goals (try simp)
      all_goals (
        by_cases hab : na = nb
        · subst hab; simp
        · have : (na : Int) ≠ nb := by omega
          simp [hab, this])
    · cases h
  · cases h

theorem linCmp_eval {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {p : Term} {c : Cmp}
    (h : linCmp Γ xs p = some c) {stk : Stack} {v : Value} (hv : Eval P I ρ stk p v) :
    ∃ na nb : Nat, na < 2 ^ c.w ∧ nb < 2 ^ c.w ∧
      Cong (modOf c.w) na (c.a.eval (xs.map fun i => intOf (ρ i))) ∧
      Cong (modOf c.w) nb (c.b.eval (xs.map fun i => intOf (ρ i))) ∧
      v = .bool (if c.pos then relInt c.rel na nb else !relInt c.rel na nb) := by
  unfold linCmp at h
  split at h
  · rename_i q
    cases hv with
    | un hq happ =>
    obtain ⟨na, nb, hna, hnb, ca, cb, rfl, hpos⟩ := linRel_eval hρ h hq
    simp only [applyUn, Option.some.injEq] at happ
    exact ⟨na, nb, hna, hnb, ca, cb, by rw [← happ, hpos]; rfl⟩
  · obtain ⟨na, nb, hna, hnb, ca, cb, rfl, hpos⟩ := linRel_eval hρ h hv
    exact ⟨na, nb, hna, hnb, ca, cb, by rw [hpos]; rfl⟩

theorem relFacts_hold {vs : List Int} {A B : Lin} {rel : Rel} {pos : Bool}
    (h : (if pos then relInt rel (A.eval vs) (B.eval vs) else !relInt rel (A.eval vs) (B.eval vs)) = true) :
    ∃ alt ∈ relFacts A B rel pos, Holds vs alt := by
  cases rel <;> cases pos <;> simp only [relInt, relFacts, ite_true, ite_false, Bool.not_eq_true',
    decide_eq_true_eq, decide_eq_false_iff_not, List.mem_cons, exists_eq_or_imp, exists_eq_left,
    Holds, forall_eq_or_imp, forall_eq, List.not_mem_nil, false_or, Bool.false_eq_true,
    Lin.eval_add, Lin.eval_sub, Lin.eval_lit, imp_false, List.mem_singleton, or_false, exists_false] at h ⊢
  all_goals omega

/- the bounds, the steps, and the rule -/

theorem linBounds_hold {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {vs : List Int} :
    ∀ (xs : List Nat) (j : Nat) (K : List Lin), linBounds Γ xs j = some K →
      (∀ k i, xs[k]? = some i → vs[j + k]? = some (intOf (ρ i))) → Holds vs K
  | [], _, K, h, _ => by simp [linBounds] at h; subst h; intro L hL; simp at hL
  | i :: xs, j, K, h, hvs => by
    simp only [linBounds] at h
    split at h
    · rename_i w rest hΓ hrest
      cases h
      have hr := linBounds_hold hρ xs (j + 1) rest hrest (fun k i' hk => by
        have := hvs (k + 1) i' (by simpa using hk)
        rwa [show j + (k + 1) = j + 1 + k by omega] at this)
      obtain ⟨n, hn, hlt⟩ := int_of_hasTy (hρ i _ hΓ)
      have hj : vs[j]? = some (n : Int) := by
        have := hvs 0 i rfl; rw [hn] at this; simpa [intOf] using this
      have hu : (Lin.unit j).eval vs = n := by simp [Lin.unit, Lin.eval, dot_unit _ j _ hj]
      intro L hL
      simp only [List.mem_cons] at hL
      rcases hL with rfl | rfl | hL
      · rw [Lin.eval_scale, hu]; omega
      · rw [Lin.eval_add, hu, Lin.eval_top]; simp only [modOf]; omega
      · exact hr L hL
    · cases h

theorem Holds.append {vs : List Int} {K K' : List Lin} (h1 : Holds vs K) (h2 : Holds vs K') : Holds vs (K ++ K') := by
  intro L hL
  rcases List.mem_append.mp hL with h | h
  · exact h1 L h
  · exact h2 L h

-- a template that holds, with both sides shown inside its sort, holds of the readings
theorem cmp_holds {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {K : List Lin}
    (hK : Holds (xs.map fun i => intOf (ρ i)) K) {p : Term} {c : Cmp} (hc : linCmp Γ xs p = some c)
    {sa sb : LinSide} (ha : sideOk K c.w c.a sa = true) (hb : sideOk K c.w c.b sb = true)
    {b : Bool} (hv : Eval P I ρ [] p (.bool b)) :
    (if c.pos then relInt c.rel (c.a.eval (xs.map fun i => intOf (ρ i))) (c.b.eval (xs.map fun i => intOf (ρ i)))
      else !relInt c.rel (c.a.eval (xs.map fun i => intOf (ρ i))) (c.b.eval (xs.map fun i => intOf (ρ i)))) = b := by
  obtain ⟨na, nb, hna, hnb, ca, cb, hval⟩ := linCmp_eval hρ hc hv
  obtain ⟨a0, a1⟩ := sideOk_sound hK ha
  obtain ⟨b0, b1⟩ := sideOk_sound hK hb
  rw [← eq_of_range ca hna a0 a1, ← eq_of_range cb hnb b0 b1]
  simp only [Value.bool.injEq] at hval
  exact hval.symm

-- the goal from the facts of one branch
theorem linClose_sound {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {goal : Term}
    {K : List Lin} {sides : List LinSide} {refutations : List (List Nat)}
    (hK : Holds (xs.map fun i => intOf (ρ i)) K) (hc : linClose Γ xs goal K sides refutations = true)
    (hdef : ∃ v, Eval P I ρ [] goal v) : Eval P I ρ [] goal (.bool true) := by
  obtain ⟨v, hv⟩ := hdef
  unfold linClose at hc
  split at hc
  · -- the goal is `false`: the facts cannot hold
    split at hc
    · exact (linRefutes_sound hK hc).elim
    · cases hc
  · split at hc
    · rename_i _ c sa sb hcmp
      simp only [Bool.and_eq_true, beq_iff_eq, List.all_eq_true] at hc
      obtain ⟨⟨⟨ha, hb'⟩, hlen⟩, hall⟩ := hc
      -- the goal has a value; where it is false, one way of that holds, and its refutation applies
      obtain ⟨na, nb, hna, hnb, ca, cb, hval⟩ := linCmp_eval hρ hcmp hv
      subst hval
      cases hbool : (if c.pos then relInt c.rel na nb else !relInt c.rel na nb)
      · exfalso
        have hrel := cmp_holds hρ hK hcmp ha hb' (hbool ▸ hv)
        have hneg : (if (!c.pos) then relInt c.rel (c.a.eval (xs.map fun i => intOf (ρ i)))
              (c.b.eval (xs.map fun i => intOf (ρ i)))
            else !relInt c.rel (c.a.eval (xs.map fun i => intOf (ρ i)))
              (c.b.eval (xs.map fun i => intOf (ρ i)))) = true := by
          revert hrel
          cases c.pos <;> cases relInt c.rel (c.a.eval (xs.map fun i => intOf (ρ i)))
            (c.b.eval (xs.map fun i => intOf (ρ i))) <;> simp
        obtain ⟨alt, hmem, hholds⟩ := relFacts_hold hneg
        obtain ⟨j, hjl, hj⟩ := List.getElem_of_mem hmem
        have hjr : j < refutations.length := by omega
        have hpair : (alt, refutations[j]) ∈ (relFacts c.a c.b c.rel (!c.pos)).zip refutations := by
          rw [List.mem_iff_getElem]
          exact ⟨j, by simp; omega, by simp [hj]⟩
        exact linRefutes_sound (hK.append hholds) (hall _ hpair)
      · exact hbool ▸ hv
    · cases hc

-- every branch of a certificate ends at the goal, and the branch that holds is one of them
theorem linTree_sound {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {templates : List Term}
    {goal : Term} (hps : ∀ p ∈ templates, Eval P I ρ [] p (.bool true)) (hdef : ∃ v, Eval P I ρ [] goal v) :
    ∀ (cert : LinCert) (K : List Lin), Holds (xs.map fun i => intOf (ρ i)) K →
      linTree Γ xs templates goal K cert = true → Eval P I ρ [] goal (.bool true)
  | .close sides refutations, K, hK, h => by
    simp only [linTree] at h
    exact linClose_sound hρ hK h hdef
  | .take t sa sb next, K, hK, h => by
    simp only [linTree] at h
    split at h
    · rename_i hf
      have hp := hps _ (List.mem_of_getElem? hf)
      cases hp
    · rename_i p hnf
      split at h
      · rename_i c hc
        split at h
        · rename_i hsides
          simp only [Bool.and_eq_true] at hsides
          split at h
          · rename_i alt halt
            cases ht : templates[t]? with
            | none => rw [ht] at hc; simp at hc
            | some q =>
            rw [ht] at hc
            simp only [Option.bind_eq_bind, Option.bind_some] at hc
            have hp := hps q (List.mem_of_getElem? ht)
            have hrel := cmp_holds hρ hK hc hsides.1 hsides.2 hp
            obtain ⟨alt', hmem, hholds⟩ := relFacts_hold hrel
            rw [halt] at hmem
            simp at hmem; subst hmem
            exact linTree_sound hρ hps hdef next _ (hK.append hholds) h
          · cases h
        · cases h
      · cases h
  | .split t sa sb left right, K, hK, h => by
    simp only [linTree] at h
    split at h
    · rename_i c hc
      split at h
      · rename_i hsides
        simp only [Bool.and_eq_true] at hsides
        split at h
        · rename_i a1 a2 halt
          simp only [Bool.and_eq_true] at h
          cases ht : templates[t]? with
          | none => rw [ht] at hc; simp at hc
          | some q =>
          rw [ht] at hc
          simp only [Option.bind_eq_bind, Option.bind_some] at hc
          have hp := hps q (List.mem_of_getElem? ht)
          have hrel := cmp_holds hρ hK hc hsides.1 hsides.2 hp
          obtain ⟨alt', hmem, hholds⟩ := relFacts_hold hrel
          rw [halt] at hmem
          simp only [List.mem_cons, List.not_mem_nil, or_false] at hmem
          rcases hmem with rfl | rfl
          · exact linTree_sound hρ hps hdef left _ (hK.append hholds) h.1
          · exact linTree_sound hρ hps hdef right _ (hK.append hholds) h.2
        · cases h
      · cases h
    · cases h

theorem rule_linDecide {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {templates : List Term} {goal : Term} {cert : LinCert}
    (hc : linCheck (paramCtx vars) (linVars vars) templates goal cert = true)
    (hps : ∀ p ∈ templates, Eval P I ρ [] p (.bool true)) (hdef : ∃ v, Eval P I ρ [] goal v) :
    Eval P I ρ [] goal (.bool true) := by
  have hΓ := Env.typed_of_wellSorted hρ
  unfold linCheck at hc
  split at hc
  · rename_i K0 hb
    have h0 : Holds ((linVars vars).map fun i => intOf (ρ i)) K0 :=
      linBounds_hold hΓ (linVars vars) 0 K0 hb (fun k i hk => by simp [List.getElem?_map, hk])
    exact linTree_sound hΓ hps hdef cert K0 h0 hc
  · cases hc

-- the linear rule over atoms, as the bit-vector one is
theorem rule_linAtoms (hP : P.wellTyped = true) (hI : I.WellTyped P)
    {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {zs : List Nat} {atoms : List Term} {τs : List Ty}
    (hnd : zs.Nodup) (hfresh : ∀ z ∈ zs, (namesOf vars).contains z = false) (hlen : zs.length = atoms.length)
    (hsc : ∀ a ∈ atoms, a.scoped 0 = true)
    (hτ : atoms.mapM (typeOf P (paramCtx vars) []) = some τs)
    (hdefs : ∀ a ∈ atoms, ∃ v, Eval P I ρ [] a v)
    {templates : List Term} {goal : Term} {cert : LinCert}
    (hc : linCheck (paramCtx (vars ++ zs.zip τs)) (linVars (vars ++ zs.zip τs)) templates goal cert = true)
    (hps : ∀ p ∈ templates, Eval P I ρ [] (p.subst (substOfList zs atoms)) (.bool true))
    (hdef : ∃ v, Eval P I ρ [] (goal.subst (substOfList zs atoms)) v) :
    Eval P I ρ [] (goal.subst (substOfList zs atoms)) (.bool true) :=
  rule_atoms hP hI hρ hnd hfresh hlen hsc hτ hdefs
    (fun _ hρ' hps' hdef' => rule_linDecide hρ' hc hps' hdef') hps hdef

end EchoKernel
