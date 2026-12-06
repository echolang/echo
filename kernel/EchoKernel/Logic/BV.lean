import EchoKernel.Core.Typing
import Std.Tactic.BVDecide.Reflect
import EchoKernel.Logic.BVLemmas

/-
the bit-vector fragment: a boolean term over fixed-width integers, read as one of Std's bit-vector
formulas so that its validity can be shown by bit-blasting and an LRAT certificate. Std's
bit-blaster and LRAT checker are proven sound in Lean, so this rule adds only the translation below
to what the kernel has to get right.

a partial operator (`/`, `%`, a shift) is read as what it computes where it is defined, which is
the only place a term that holds it evaluates. a signed `/` and `%` go through each operand's sign
mask and a cast through an extract or an append (`BVLemmas.lean`). a variable is read at the sort the
sequent gives it, and no wider than 64 bits
-/

namespace EchoKernel
open Std.Tactic.BVDecide

-- `a - b`, as Std's formulas spell it
def bvSub {w : Nat} (a b : BVExpr w) : BVExpr w := .bin a .add (.bin (.un .not b) .add (.const 1))

-- all ones where a is negative, zero elsewhere
def bvMask {w : Nat} (a : BVExpr w) : BVExpr w := .un (.arithShiftRightConst (w - 1)) a

def bvAbs {w : Nat} (a : BVExpr w) : BVExpr w := bvSub (.bin a .xor (bvMask a)) (bvMask a)

def bvSdiv {w : Nat} (a b : BVExpr w) : BVExpr w :=
  bvSub (.bin (.bin (bvAbs a) .udiv (bvAbs b)) .xor (.bin (bvMask a) .xor (bvMask b))) (.bin (bvMask a) .xor (bvMask b))

def bvSrem {w : Nat} (a b : BVExpr w) : BVExpr w :=
  bvSub (.bin (.bin (bvAbs a) .umod (bvAbs b)) .xor (bvMask a)) (bvMask a)

-- a cast from `from_` bits to `to`: the low bits, or the bits it widens by above them, copies of
-- the sign for a signed source
def bvCast {from_ : Nat} (signed : Bool) (to : Nat) (A : BVExpr from_) : BVExpr to :=
  if h : to ≤ from_ then .extract 0 to A
  else if signed then
    .append (.replicate (to - from_) (.extract (from_ - 1) 1 A) (by omega) : BVExpr (to - from_)) A (by omega)
  else .append (.const 0#(to - from_)) A (by omega)

def bvTerm (Γ : Ctx) (w : Nat) : Term → Option (BVExpr w)
  | .var i (.int w' s) =>
    if Γ i = some (.int w' s) ∧ w' = w ∧ w ≤ 64 then some (.var i) else none
  | .int (.int w' _) n => if w' = w then some (.const (BitVec.ofNat w n)) else none
  | .bin op (.int w' signed) (.int w'' _) a b =>
    if w' = w ∧ w'' = w then
      match bvTerm Γ w a, bvTerm Γ w b with
      | some A, some B =>
        match op with
        | .add => some (.bin A .add B)
        | .mul => some (.bin A .mul B)
        | .bitAnd => some (.bin A .and B)
        | .bitOr => some (.bin A .or B)
        | .bitXor => some (.bin A .xor B)
        | .sub => some (.bin A .add (.bin (.un .not B) .add (.const 1)))
        -- read only where defined: a nonzero divisor, a count below the width
        | .div => some (if signed then bvSdiv A B else .bin A .udiv B)
        | .rem => some (if signed then bvSrem A B else .bin A .umod B)
        | .shl => some (.shiftLeft A B)
        | .shr => some (if signed then .arithShiftRight A B else .shiftRight A B)
        | _ => none
      | _, _ => none
    else none
  | .un .cast (.int w' _) (.int w'' s) a =>
    if w' = w ∧ w'' ≤ 64 then (bvTerm Γ w'' a).map (bvCast s w) else none
  | .un op (.int w' _) (.int w'' _) a =>
    if w' = w ∧ w'' = w then
      match bvTerm Γ w a with
      | some A =>
        match op with
        | .neg => some (.bin (.un .not A) .add (.const 1))
        | .bitNot => some (.un .not A)
        | _ => none
      | none => none
    else none
  | _ => none

-- `a < b` at a sort, read as a formula
def bvLt (w : Nat) (signed : Bool) (A B : BVExpr w) : BVLogicalExpr :=
  if signed then
    .gate .xor (.gate .xor (.literal (.getLsbD A (w - 1))) (.literal (.getLsbD B (w - 1))))
      (.literal (.bin A .ult B))
  else .literal (.bin A .ult B)

def bvForm (Γ : Ctx) : Term → Option BVLogicalExpr
  | .bool b => some (.const b)
  | .un .not .bool .bool p => (bvForm Γ p).map .not
  | .ite c t e =>
    match bvForm Γ c, bvForm Γ t, bvForm Γ e with
    | some C, some T, some E => some (.ite C T E)
    | _, _, _ => none
  | .bin .eq .bool .bool p q =>
    match bvForm Γ p, bvForm Γ q with
    | some P, some Q => some (.gate .beq P Q)
    | _, _ => none
  | .bin .eq .bool (.int w _) a b =>
    match bvTerm Γ w a, bvTerm Γ w b with
    | some A, some B => some (.literal (.bin A .eq B))
    | _, _ => none
  | .bin .lt .bool (.int w s) a b =>
    match bvTerm Γ w a, bvTerm Γ w b with
    | some A, some B => some (bvLt w s A B)
    | _, _ => none
  | .bin .le .bool (.int w s) a b =>
    match bvTerm Γ w a, bvTerm Γ w b with
    | some A, some B => some (.not (bvLt w s B A))
    | _, _ => none
  | _ => none

-- premises imply the goal
def bvImplies (premises : List BVLogicalExpr) (goal : BVLogicalExpr) : BVLogicalExpr :=
  .gate .or (.not (premises.foldr (.gate .and) (.const true))) goal

end EchoKernel
