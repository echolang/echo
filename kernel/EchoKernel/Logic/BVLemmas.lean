import Std.Tactic.BVDecide.Bitblast

/-
signed division by unsigned division, through each operand's sign mask, a cast as an extract or
an append, and a choice between two values by a mask: what lets the bit-vector rule read operations
Std's formulas have no operator for
-/

namespace EchoKernel.BVLemmas
open BitVec

theorem mask_false {w : Nat} {x : BitVec w} (h : x.msb = false) : x.sshiftRight (w - 1) = 0#w := by
  rw [sshiftRight_eq_of_msb_false h]
  apply BitVec.eq_of_toNat_eq
  simp only [toNat_ushiftRight, toNat_ofNat, Nat.zero_mod]
  have := (msb_eq_false_iff_two_mul_lt).mp h
  rw [Nat.shiftRight_eq_div_pow]
  apply Nat.div_eq_of_lt
  cases w with
  | zero => simp at this ⊢; omega
  | succ w => simp [Nat.pow_succ] at this ⊢; omega

theorem mask_true {w : Nat} {x : BitVec w} (h : x.msb = true) : x.sshiftRight (w - 1) = allOnes w := by
  rw [sshiftRight_eq_of_msb_true h]
  have hn : (~~~x).msb = false := by simp [h]
  have := mask_false hn
  rw [sshiftRight_eq_of_msb_false hn] at this
  rw [this]; simp

theorem sub_allOnes' {w : Nat} (x : BitVec w) : x - allOnes w = x + 1#w := by
  apply BitVec.eq_of_toNat_eq
  simp only [toNat_sub, toNat_add, toNat_allOnes, toNat_ofNat]
  have hp : 0 < 2 ^ w := Nat.two_pow_pos w
  have hx := x.isLt
  rcases Nat.lt_or_ge 1 (2 ^ w) with h | h
  · rw [Nat.mod_eq_of_lt h]
    have : 2 ^ w - (2 ^ w - 1) = 1 := by omega
    rw [this, Nat.add_comm]
  · have : 2 ^ w = 1 := by omega
    rw [this]; simp [Nat.mod_one]

theorem not_sub_allOnes {w : Nat} (x : BitVec w) : ~~~x - allOnes w = -x := by
  rw [sub_allOnes', neg_eq_not_add]

theorem abs_false {w : Nat} {x : BitVec w} (h : x.msb = false) : (x ^^^ x.sshiftRight (w - 1)) - x.sshiftRight (w - 1) = x := by
  rw [mask_false h]; simp

theorem abs_true {w : Nat} {x : BitVec w} (h : x.msb = true) : (x ^^^ x.sshiftRight (w - 1)) - x.sshiftRight (w - 1) = -x := by
  rw [mask_true h, xor_allOnes, not_sub_allOnes]

theorem flip_zero {w : Nat} (q : BitVec w) : (q ^^^ 0#w) - 0#w = q := by simp
theorem flip_ones {w : Nat} (q : BitVec w) : (q ^^^ allOnes w) - allOnes w = -q := by
  rw [xor_allOnes, not_sub_allOnes]

theorem sdiv_masked {w : Nat} (x y : BitVec w) :
    x.sdiv y = (((x ^^^ x.sshiftRight (w - 1)) - x.sshiftRight (w - 1)) /
      ((y ^^^ y.sshiftRight (w - 1)) - y.sshiftRight (w - 1)) ^^^ (x.sshiftRight (w - 1) ^^^ y.sshiftRight (w - 1)))
      - (x.sshiftRight (w - 1) ^^^ y.sshiftRight (w - 1)) := by
  rw [sdiv_eq]
  cases hx : x.msb <;> cases hy : y.msb <;>
    simp [hx, hy, mask_false, mask_true, not_sub_allOnes, xor_allOnes]

theorem srem_masked {w : Nat} (x y : BitVec w) :
    x.srem y = ((((x ^^^ x.sshiftRight (w - 1)) - x.sshiftRight (w - 1)) %
      ((y ^^^ y.sshiftRight (w - 1)) - y.sshiftRight (w - 1))) ^^^ x.sshiftRight (w - 1))
      - x.sshiftRight (w - 1) := by
  rw [srem_eq]
  cases hx : x.msb <;> cases hy : y.msb <;>
    simp [hx, hy, mask_false, mask_true, not_sub_allOnes, xor_allOnes]

-- `x ||| -x` has its top bit set exactly where x is not zero
theorem msb_or_neg {w : Nat} (x : BitVec w) : (x ||| -x).msb = (x != 0#w) := by
  rw [msb_or, msb_neg]
  by_cases h0 : x = 0#w
  · subst h0; simp
  · by_cases hm : x = intMin w
    · subst hm
      cases w with
      | zero => exact absurd (Subsingleton.elim _ _) h0
      | succ w => simp [msb_intMin, h0]
    · cases hx : x.msb <;> simp [h0, hm]

-- all ones where x is zero, zero elsewhere: what lets a term choose between two values
theorem zero_mask {w : Nat} (x : BitVec w) :
    ~~~((x ||| -x).sshiftRight (w - 1)) = if x = 0#w then allOnes w else 0#w := by
  by_cases h0 : x = 0#w
  · have hm : (x ||| -x).msb = false := by rw [msb_or_neg]; simp [h0]
    rw [mask_false hm]; simp [h0]
  · have hm : (x ||| -x).msb = true := by rw [msb_or_neg]; simp [h0]
    rw [mask_true hm]; simp [h0]

-- a cast is an extract, or the bits it widens by appended above
theorem rec_eq_cast {a b : Nat} (h : a = b) (x : BitVec a) : (h ▸ x : BitVec b) = x.cast h := by
  subst h; simp

theorem replicate_msb {v n : Nat} (x : BitVec v) (h : 1 * n = n) :
    (BitVec.replicate n (x.extractLsb' (v - 1) 1)).cast h = if x.msb then allOnes n else 0#n := by
  ext i hi
  simp only [getElem_cast, getElem_replicate]
  cases hm : x.msb <;> simp [msb_eq_getLsbD_last] at hm <;> simp [getElem_extractLsb', Nat.mod_one, hm]

theorem cast_narrow {v w : Nat} (s : Bool) (x : BitVec v) (h : w ≤ v) :
    (if s then x.signExtend w else x.setWidth w) = x.extractLsb' 0 w := by
  cases s <;> simp [signExtend_eq_setWidth_of_le _ h, setWidth_eq_extractLsb' h]

theorem cast_zero {v w : Nat} (x : BitVec v) (h : v < w) (h2 : w = (w - v) + v) :
    (h2 ▸ (0#(w - v) ++ x) : BitVec w) = x.setWidth w := by
  rw [rec_eq_cast, setWidth_eq_append (by omega)]

theorem cast_sign {v w : Nat} (x : BitVec v) (h : v < w) (h1 : w - v = 1 * (w - v)) (h2 : w = (w - v) + v) :
    (h2 ▸ ((h1 ▸ BitVec.replicate (w - v) (x.extractLsb' (v - 1) 1) : BitVec (w - v)) ++ x) : BitVec w) =
      x.signExtend w := by
  rw [rec_eq_cast, rec_eq_cast, signExtend_eq_append_of_le (by omega), replicate_msb]

end EchoKernel.BVLemmas
