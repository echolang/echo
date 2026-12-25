import EchoKernel.Logic.Linear
import EchoKernel.Logic.Lemmas
import EchoKernel.Logic.SoundBVAtoms

/-
the linear rule is sound because a value is its integer reading modulo 2^w (`linTerm_cong`), and a
reading shown inside its sort's range, `[0, 2^w)` or `[-2^(w-1), 2^(w-1))`, is what the value's bits
mean (`readAt_eq_of_range`). every fact the checker keeps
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

theorem Cong.mul {M a b c d : Int} (h1 : Cong M a b) (h2 : Cong M c d) : Cong M (a * c) (b * d) :=
  (h2.mul_left a).trans (by have := h1.mul_left d; rwa [Int.mul_comm d a, Int.mul_comm d b] at this)

-- agreeing modulo a multiple is agreeing modulo the factor
theorem Cong.of_dvd {M N a b : Int} (hd : M ∣ N) (h : Cong N a b) : Cong M a b := Int.dvd_trans hd h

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

-- a signed sort's top is twice its sign bit
theorem modOf_half {w : Nat} (hw : 0 < w) : modOf w = 2 * half w := by
  obtain ⟨k, rfl⟩ : ∃ k, w = k + 1 := ⟨w - 1, by omega⟩
  simp only [modOf, half, Nat.add_sub_cancel, Nat.pow_succ]
  rw [Int.natCast_mul]; simp; omega

theorem half_pos (w : Nat) : 0 < half w := by
  simp only [half]; exact Int.natCast_pos.mpr (two_pow_pos _)

theorem cong_sread (w n : Nat) : Cong (modOf w) n (sread w n) := by
  unfold sread
  split
  · exact Cong.refl _ _
  · exact ⟨1, by simp only [modOf]; omega⟩

theorem cong_readAt (s : Bool) (w n : Nat) : Cong (modOf w) n (readAt s w n) := by
  unfold readAt
  split
  · exact cong_sread w n
  · exact Cong.refl _ _

-- the lowest and the highest reading of a sort
def lowOf (s : Bool) (w : Nat) : Int := if s then -half w else 0
def highOf (s : Bool) (w : Nat) : Int := if s then half w - 1 else modOf w - 1

theorem sread_range {w n : Nat} (hn : n < 2 ^ w) (hw : 0 < w) : -half w ≤ sread w n ∧ sread w n < half w := by
  have hM := modOf_half hw
  have hn' : (n : Int) < modOf w := by simp only [modOf]; omega
  unfold sread
  split
  · rename_i h
    have : ((2 * n : Nat) : Int) < modOf w := by simp only [modOf]; omega
    have := half_pos w
    constructor <;> omega
  · rename_i h
    have : modOf w ≤ ((2 * n : Nat) : Int) := by simp only [modOf]; omega
    simp only [modOf] at hM hn' this ⊢
    constructor <;> omega

theorem readAt_range {s : Bool} {w n : Nat} (hn : n < 2 ^ w) (hw : s = true → 0 < w) :
    lowOf s w ≤ readAt s w n ∧ readAt s w n ≤ highOf s w := by
  cases s
  · simp only [lowOf, highOf, readAt, Bool.false_eq_true, ite_false, modOf]; omega
  · have := sread_range hn (hw rfl)
    simp only [lowOf, highOf, readAt, ite_true]; omega

-- a pattern's reading as a signed integer is what `BitVec` makes of it
theorem toInt_eq_sread {w : Nat} (x : BitVec w) : x.toInt = sread w x.toNat := by
  rw [BitVec.toInt_eq_toNat_cond]; rfl

theorem toInt_bv {w n : Nat} (hn : n < 2 ^ w) : (Bits.bv w n).toInt = sread w n := by
  rw [toInt_eq_sread]; simp only [Bits.bv, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hn]

-- two patterns that read as one integer are one pattern
theorem readAt_inj {s : Bool} {w na nb : Nat} (ha : na < 2 ^ w) (hb : nb < 2 ^ w)
    (h : readAt s w na = readAt s w nb) : na = nb := by
  cases s
  · simp only [readAt, Bool.false_eq_true, ite_false] at h; omega
  · simp only [readAt, ite_true, sread] at h
    have ha' : (na : Int) < ((2 ^ w : Nat) : Int) := by omega
    have hb' : (nb : Int) < ((2 ^ w : Nat) : Int) := by omega
    split at h <;> split at h <;> omega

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

theorem withCuts_holds {vs : List Int} : ∀ {K K' : List Lin} {cuts : List (LinCombo × Lin)},
    Holds vs K → withCuts K cuts = some K' → Holds vs K'
  | K, K', [], hK, h => by simp only [withCuts, Option.some.injEq] at h; subst h; exact hK
  | K, K', (c, T) :: rest, hK, h => by
    simp only [withCuts] at h
    split at h
    · rename_i hd
      have hT := derives_sound hK hd
      have hK' : Holds vs (K ++ [T]) := by
        intro L hL
        rcases List.mem_append.mp hL with h' | h'
        · exact hK L h'
        · simp at h'; subst h'; exact hT
      exact withCuts_holds hK' h
    · cases h

theorem linRefutesBy_sound {vs : List Int} {K : List Lin} {r : LinRef}
    (hK : Holds vs K) (h : linRefutesBy K r = true) : False := by
  simp only [linRefutesBy] at h
  split at h
  · rename_i K' hc
    exact linRefutes_sound (withCuts_holds hK hc) h
  · cases h

theorem Lin.eval_aboveLow (vs : List Int) (s : Bool) (w : Nat) (A : Lin) :
    (Lin.aboveLow s w A).eval vs = lowOf s w - A.eval vs := by
  cases s <;> simp only [Lin.aboveLow, lowOf, Lin.eval_add, Lin.eval_scale, Lin.eval_lit, Bool.false_eq_true,
    ite_false, ite_true] <;> omega

theorem Lin.eval_belowTop (vs : List Int) (s : Bool) (w : Nat) (A : Lin) :
    (Lin.belowTop s w A).eval vs = A.eval vs - highOf s w := by
  cases s <;> simp only [Lin.belowTop, highOf, Lin.eval_add, Lin.eval_top, Lin.eval_lit, Bool.false_eq_true,
    ite_false, ite_true] <;> omega

theorem sideOk_sound {vs : List Int} {K : List Lin} {w : Nat} {sg : Bool} {A : Lin} {s : LinSide}
    (hK : Holds vs K) (h : sideOk K w sg A s = true) : lowOf sg w ≤ A.eval vs ∧ A.eval vs ≤ highOf sg w := by
  simp only [sideOk, Bool.and_eq_true] at h
  have h1 := derives_sound hK h.1
  have h2 := derives_sound hK h.2
  rw [Lin.eval_aboveLow] at h1
  rw [Lin.eval_belowTop] at h2
  omega

/- reading a term -/

def intOf : Value → Int
  | .int n => n
  | _ => 0

-- what a variable of a sort reads as
def readOf : Option Ty → Value → Int
  | some (.int w s), .int n => readAt s w n
  | _, v => intOf v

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

-- an unsigned value widened is the value itself
theorem cast_widen {v w n : Nat} (hn : n < 2 ^ v) (hvw : v ≤ w) : Bits.cast false v w n = n := by
  have hw : n < 2 ^ w := Nat.lt_of_lt_of_le hn (Nat.pow_le_pow_right (by decide) hvw)
  simp only [Bits.cast, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_setWidth, BitVec.toNat_ofNat,
    Nat.mod_eq_of_lt hn, Nat.mod_eq_of_lt hw]

-- narrowed, signed or not, a value keeps its low bits
theorem cast_narrow (s : Bool) {v w n : Nat} (hn : n < 2 ^ v) (hwv : w ≤ v) : Bits.cast s v w n = n % 2 ^ w := by
  cases s
  · simp only [Bits.cast, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_setWidth, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hn]
  · simp only [Bits.cast, Bits.bv, ite_true, BitVec.signExtend_eq_setWidth_of_le _ hwv, BitVec.toNat_setWidth,
      BitVec.toNat_ofNat, Nat.mod_eq_of_lt hn]

-- widened, a value agrees with its reading modulo the wider top, the sign extending as its sort says
theorem cast_widen_cong (s : Bool) {v w n : Nat} (hn : n < 2 ^ v) (hvw : v ≤ w) :
    Bits.cast s v w n < 2 ^ w ∧ Cong (modOf w) (Bits.cast s v w n) (readAt s v n) := by
  cases s
  · rw [cast_widen hn hvw]
    exact ⟨Nat.lt_of_lt_of_le hn (Nat.pow_le_pow_right (by decide) hvw), Cong.refl _ _⟩
  · simp only [Bits.cast, ite_true, readAt]
    refine ⟨bits_lt _, ?_⟩
    have e : sread w ((Bits.bv v n).signExtend w).toNat = sread v n := by
      rw [← toInt_eq_sread, BitVec.toInt_signExtend_of_le hvw, toInt_bv hn]
    rw [← e]
    exact cong_sread _ _

theorem modOf_dvd {w v : Nat} (h : w ≤ v) : modOf w ∣ modOf v := by
  simp only [modOf]; exact Int.natCast_dvd_natCast.mpr (Nat.pow_dvd_pow 2 h)

theorem unit_reads {Γ : Ctx} {ρ : Env} {xs : List Nat} {i j w n : Nat} {s : Bool}
    (hj : varIndex xs i = some j) (hΓ : Γ i = some (.int w s)) (hn : ρ i = .int n) :
    (Lin.unit j).eval (xs.map fun i => readOf (Γ i) (ρ i)) = readAt s w n := by
  have hx : (xs.map fun i => readOf (Γ i) (ρ i))[j]? = some (readAt s w n) := by
    rw [List.getElem?_map, varIndex_get hj]; simp [hn, hΓ, readOf]
  simp only [Lin.unit, Lin.eval, dot_unit _ j _ hx, Int.add_zero]

theorem linTerm_cong {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} :
    ∀ (w : Nat) (t : Term) (L : Lin), linTerm Γ xs w t = some L →
      ∀ {stk : Stack} {v : Value}, Eval P I ρ stk t v →
        ∃ n, v = .int n ∧ n < 2 ^ w ∧ Cong (modOf w) n (L.eval (xs.map fun i => readOf (Γ i) (ρ i)))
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
        rw [unit_reads hj hΓ hn]
        exact cong_readAt _ _ _
    · cases h
  | w, .int ty n0, L, h, stk, v, hv => by
    cases ty <;> simp only [linTerm] at h <;> try contradiction
    split at h
    · rename_i hw; subst hw; cases h; cases hv
      refine ⟨_, rfl, Nat.mod_lt _ (two_pow_pos _), ?_⟩
      simp only [Lin.eval_lit, Ty.width]; exact cong_readAt _ _ _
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
            rw [Lin.eval_scale]; exact (cong_readAt _ _ _).mul cb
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
            rw [Lin.eval_scale, Int.mul_comm]; exact (cong_readAt _ _ _).mul ca
          · cases h
        · cases h
    · cases h
  | w, .un op ty aty a, L, h, stk, v, hv => by
    cases op
    case cast =>
      cases ty with
      | int w' sw =>
        cases aty with
        | int wv s =>
          simp only [linTerm] at h
          split at h
          · rename_i hw; subst hw
            cases hv with
            | un hva happ =>
            split at h
            · rename_i hwv
              obtain ⟨na, rfl, hna, ca⟩ := linTerm_cong hρ _ a L h hva
              simp only [applyUn, Ty.width, Ty.signed, Option.some.injEq] at happ
              subst happ
              rw [cast_narrow s hna hwv]
              exact ⟨_, rfl, Nat.mod_lt _ (two_pow_pos _),
                (cong_natMod _ na).trans (Cong.of_dvd (modOf_dvd hwv) ca)⟩
            · rename_i hwv
              cases a with
              | var i ty =>
                cases ty with
                | int v' s' =>
                  simp only at h
                  split at h
                  · rename_i hc
                    obtain ⟨hΓ, rfl, rfl⟩ := hc
                    cases hj : varIndex xs i with
                    | none => simp [hj] at h
                    | some j =>
                      simp [hj] at h; subst h
                      cases hva
                      obtain ⟨n, hn, hlt⟩ := int_of_hasTy (hρ i _ hΓ)
                      rw [hn] at happ
                      simp only [applyUn, Ty.width, Ty.signed, Option.some.injEq] at happ
                      subst happ
                      obtain ⟨hlt', hc'⟩ := cast_widen_cong (w := w') _ hlt (by omega)
                      refine ⟨_, rfl, hlt', ?_⟩
                      rw [unit_reads hj hΓ hn]
                      exact hc'
                  · cases h
                | _ => simp at h
              | _ => simp at h
          · cases h
        | _ => simp [linTerm] at h
      | _ => simp [linTerm] at h
    all_goals (cases ty <;> cases aty <;> simp only [linTerm] at h <;> try contradiction)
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

-- a reading shown inside the sort is what the value's bits mean
theorem readAt_eq_of_range {s : Bool} {w n : Nat} {x : Int} (hc : Cong (modOf w) n x) (hn : n < 2 ^ w)
    (hw : s = true → 0 < w) (h0 : lowOf s w ≤ x) (h1 : x ≤ highOf s w) : readAt s w n = x := by
  cases s
  · simp only [lowOf, highOf, Bool.false_eq_true, ite_false] at h0 h1
    simp only [readAt, Bool.false_eq_true, ite_false]
    exact eq_of_cong hc (Int.natCast_nonneg _) (by simp only [modOf]; omega) h0 (by omega)
  · have hw' := hw rfl
    simp only [lowOf, highOf, ite_true] at h0 h1
    simp only [readAt, ite_true]
    obtain ⟨r0, r1⟩ := sread_range hn hw'
    have hM := modOf_half hw'
    have hc' : Cong (modOf w) (sread w n + half w) (x + half w) :=
      ((cong_sread w n).symm.trans hc).add (Cong.refl _ _)
    have := eq_of_cong hc' (by omega) (by omega) (by omega) (by omega)
    omega

def relInt : Rel → Int → Int → Bool
  | .le, x, y => decide (x ≤ y)
  | .lt, x, y => decide (x < y)
  | .eq, x, y => decide (x = y)

-- an ordering of patterns is the ordering of what they read as
theorem bits_lt_read (s : Bool) {w na nb : Nat} (ha : na < 2 ^ w) (hb : nb < 2 ^ w) :
    Bits.lt s w na nb = decide (readAt s w na < readAt s w nb) := by
  cases s
  · simp only [Bits.lt, Bits.bv, readAt, Bool.false_eq_true, ite_false, BitVec.ult_eq_decide, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb]
    simp
  · simp only [Bits.lt, readAt, ite_true]
    rw [← toInt_bv ha, ← toInt_bv hb]
    exact Bool.eq_iff_iff.mpr (by rw [decide_eq_true_iff]; exact BitVec.slt_iff_toInt_lt)

theorem bits_le_read (s : Bool) {w na nb : Nat} (ha : na < 2 ^ w) (hb : nb < 2 ^ w) :
    Bits.le s w na nb = decide (readAt s w na ≤ readAt s w nb) := by
  cases s
  · simp only [Bits.le, Bits.bv, readAt, Bool.false_eq_true, ite_false, BitVec.ule_eq_decide, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb]
    simp
  · simp only [Bits.le, readAt, ite_true]
    rw [← toInt_bv ha, ← toInt_bv hb]
    exact Bool.eq_iff_iff.mpr (by rw [decide_eq_true_iff]; exact BitVec.sle_iff_toInt_le)

theorem linRel_eval {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {pos : Bool} {p : Term} {c : Cmp}
    (h : linRel Γ xs pos p = some c) {stk : Stack} {v : Value} (hv : Eval P I ρ stk p v) :
    ∃ na nb : Nat, na < 2 ^ c.w ∧ nb < 2 ^ c.w ∧ (c.signed = true → 0 < c.w) ∧
      Cong (modOf c.w) na (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i))) ∧
      Cong (modOf c.w) nb (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i))) ∧
      v = .bool (relInt c.rel (readAt c.signed c.w na) (readAt c.signed c.w nb)) ∧ c.pos = pos := by
  unfold linRel at h
  split at h
  · rename_i op w s a b
    split at h
    · cases h
    · rename_i hs
      split at h
      · rename_i rel A B hrel hA hB
        cases h
        cases hv with
        | bin hva hvb happ =>
        obtain ⟨na, rfl, hna, ca⟩ := linTerm_cong hρ _ a A hA hva
        obtain ⟨nb, rfl, hnb, cb⟩ := linTerm_cong hρ _ b B hB hvb
        refine ⟨na, nb, hna, hnb, fun h' => Nat.pos_of_ne_zero fun hw0 => hs ⟨h', hw0⟩, ca, cb, ?_, rfl⟩
        cases op <;> simp [relOf] at hrel <;> subst hrel <;>
          simp only [applyBin, Ty.width, Ty.signed, Option.some.injEq] at happ <;> subst happ
        · simp only [relInt, Value.bool.injEq]
          by_cases hab : na = nb
          · subst hab; simp
          · have : readAt s w na ≠ readAt s w nb := fun e => hab (readAt_inj hna hnb e)
            simp [hab, this]
        · rw [bits_lt_read s hna hnb]; rfl
        · rw [bits_le_read s hna hnb]; rfl
      · cases h
  · cases h

theorem linCmp_eval {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {p : Term} {c : Cmp}
    (h : linCmp Γ xs p = some c) {stk : Stack} {v : Value} (hv : Eval P I ρ stk p v) :
    ∃ na nb : Nat, na < 2 ^ c.w ∧ nb < 2 ^ c.w ∧ (c.signed = true → 0 < c.w) ∧
      Cong (modOf c.w) na (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i))) ∧
      Cong (modOf c.w) nb (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i))) ∧
      v = .bool (if c.pos then relInt c.rel (readAt c.signed c.w na) (readAt c.signed c.w nb)
        else !relInt c.rel (readAt c.signed c.w na) (readAt c.signed c.w nb)) := by
  unfold linCmp at h
  split at h
  · rename_i q
    cases hv with
    | un hq happ =>
    obtain ⟨na, nb, hna, hnb, hw, ca, cb, rfl, hpos⟩ := linRel_eval hρ h hq
    simp only [applyUn, Option.some.injEq] at happ
    exact ⟨na, nb, hna, hnb, hw, ca, cb, by rw [← happ, hpos]; rfl⟩
  · obtain ⟨na, nb, hna, hnb, hw, ca, cb, rfl, hpos⟩ := linRel_eval hρ h hv
    exact ⟨na, nb, hna, hnb, hw, ca, cb, by rw [hpos]; rfl⟩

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
      (∀ k i, xs[k]? = some i → vs[j + k]? = some (readOf (Γ i) (ρ i))) → Holds vs K
  | [], _, K, h, _ => by simp [linBounds] at h; subst h; intro L hL; simp at hL
  | i :: xs, j, K, h, hvs => by
    simp only [linBounds] at h
    split at h
    · rename_i w s rest hΓ hrest
      split at h
      · cases h
      · rename_i hs
        cases h
        have hr := linBounds_hold hρ xs (j + 1) rest hrest (fun k i' hk => by
          have := hvs (k + 1) i' (by simpa using hk)
          rwa [show j + (k + 1) = j + 1 + k by omega] at this)
        obtain ⟨n, hn, hlt⟩ := int_of_hasTy (hρ i _ hΓ)
        have hj : vs[j]? = some (readAt s w n) := by
          have := hvs 0 i rfl; rw [hn, hΓ] at this; simpa [readOf] using this
        have hu : (Lin.unit j).eval vs = readAt s w n := by simp [Lin.unit, Lin.eval, dot_unit _ j _ hj]
        obtain ⟨r0, r1⟩ := readAt_range hlt (fun h' => Nat.pos_of_ne_zero fun hw0 => hs ⟨h', hw0⟩)
        intro L hL
        simp only [List.mem_cons] at hL
        rcases hL with rfl | rfl | hL
        · rw [Lin.eval_aboveLow, hu]; omega
        · rw [Lin.eval_belowTop, hu]; omega
        · exact hr L hL
    · cases h

theorem Holds.append {vs : List Int} {K K' : List Lin} (h1 : Holds vs K) (h2 : Holds vs K') : Holds vs (K ++ K') := by
  intro L hL
  rcases List.mem_append.mp hL with h | h
  · exact h1 L h
  · exact h2 L h

-- a template that holds, with both sides shown inside its sort, holds of the readings
theorem cmp_holds {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {K : List Lin}
    (hK : Holds (xs.map fun i => readOf (Γ i) (ρ i)) K) {p : Term} {c : Cmp} (hc : linCmp Γ xs p = some c)
    {sa sb : LinSide} (ha : sideOk K c.w c.signed c.a sa = true) (hb : sideOk K c.w c.signed c.b sb = true)
    {b : Bool} (hv : Eval P I ρ [] p (.bool b)) :
    (if c.pos then relInt c.rel (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i))) (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i)))
      else !relInt c.rel (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i))) (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i)))) = b := by
  obtain ⟨na, nb, hna, hnb, hw, ca, cb, hval⟩ := linCmp_eval hρ hc hv
  obtain ⟨a0, a1⟩ := sideOk_sound hK ha
  obtain ⟨b0, b1⟩ := sideOk_sound hK hb
  rw [← readAt_eq_of_range ca hna hw a0 a1, ← readAt_eq_of_range cb hnb hw b0 b1]
  simp only [Value.bool.injEq] at hval
  exact hval.symm

-- the goal from the facts of one branch
theorem linClose_sound {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {goal : Term}
    {K : List Lin} {sides : List LinSide} {refutations : List LinRef}
    (hK : Holds (xs.map fun i => readOf (Γ i) (ρ i)) K) (hc : linClose Γ xs goal K sides refutations = true)
    (hdef : ∃ v, Eval P I ρ [] goal v) : Eval P I ρ [] goal (.bool true) := by
  obtain ⟨v, hv⟩ := hdef
  unfold linClose at hc
  split at hc
  · -- the goal is `false`: the facts cannot hold
    split at hc
    · exact (linRefutesBy_sound hK hc).elim
    · cases hc
  · split at hc
    · rename_i _ c sa sb hcmp
      simp only [Bool.and_eq_true, beq_iff_eq, List.all_eq_true] at hc
      obtain ⟨⟨⟨ha, hb'⟩, hlen⟩, hall⟩ := hc
      -- the goal has a value; where it is false, one way of that holds, and its refutation applies
      obtain ⟨na, nb, hna, hnb, hw, ca, cb, hval⟩ := linCmp_eval hρ hcmp hv
      subst hval
      cases hbool : (if c.pos then relInt c.rel (readAt c.signed c.w na) (readAt c.signed c.w nb)
          else !relInt c.rel (readAt c.signed c.w na) (readAt c.signed c.w nb))
      · exfalso
        have hrel := cmp_holds hρ hK hcmp ha hb' (hbool ▸ hv)
        have hneg : (if (!c.pos) then relInt c.rel (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i)))
              (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i)))
            else !relInt c.rel (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i)))
              (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i)))) = true := by
          revert hrel
          cases c.pos <;> cases relInt c.rel (c.a.eval (xs.map fun i => readOf (Γ i) (ρ i)))
            (c.b.eval (xs.map fun i => readOf (Γ i) (ρ i))) <;> simp
        obtain ⟨alt, hmem, hholds⟩ := relFacts_hold hneg
        obtain ⟨j, hjl, hj⟩ := List.getElem_of_mem hmem
        have hjr : j < refutations.length := by omega
        have hpair : (alt, refutations[j]) ∈ (relFacts c.a c.b c.rel (!c.pos)).zip refutations := by
          rw [List.mem_iff_getElem]
          exact ⟨j, by simp; omega, by simp [hj]⟩
        exact linRefutesBy_sound (hK.append hholds) (hall _ hpair)
      · exact hbool ▸ hv
    · cases hc

-- every branch of a certificate ends at the goal, and the branch that holds is one of them
theorem linTree_sound {Γ : Ctx} {ρ : Env} (hρ : Env.typed P Γ ρ) {xs : List Nat} {templates : List Term}
    {goal : Term} (hps : ∀ p ∈ templates, Eval P I ρ [] p (.bool true)) (hdef : ∃ v, Eval P I ρ [] goal v) :
    ∀ (cert : LinCert) (K : List Lin), Holds (xs.map fun i => readOf (Γ i) (ρ i)) K →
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
  | .cut c T next, K, hK, h => by
    simp only [linTree, Bool.and_eq_true] at h
    have hT := derives_sound hK h.1
    have hK' : Holds (xs.map fun i => readOf (Γ i) (ρ i)) (K ++ [T]) := by
      intro L hL
      rcases List.mem_append.mp hL with h' | h'
      · exact hK L h'
      · simp at h'; subst h'; exact hT
    exact linTree_sound hρ hps hdef next _ hK' h.2

theorem rule_linDecide {vars : List (Nat × Ty)} {ρ : Env} (hρ : Env.wellSorted P ρ vars)
    {templates : List Term} {goal : Term} {cert : LinCert}
    (hc : linCheck (paramCtx vars) (linVars vars) templates goal cert = true)
    (hps : ∀ p ∈ templates, Eval P I ρ [] p (.bool true)) (hdef : ∃ v, Eval P I ρ [] goal v) :
    Eval P I ρ [] goal (.bool true) := by
  have hΓ := Env.typed_of_wellSorted hρ
  unfold linCheck at hc
  split at hc
  · rename_i K0 hb
    have h0 : Holds ((linVars vars).map fun i => readOf (paramCtx vars i) (ρ i)) K0 :=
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
