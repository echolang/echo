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
sequent gives it, and no wider than 64 bits. a boolean variable is the lowest bit of its word.

a value of a datatype is read as the index of its constructor, 64 bits wide. a `match` over one is
a chain of tests of that index, and an equality is one test where no constructor holds a field,
because there the index is all a value is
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

-- all ones where `x` is zero, zero elsewhere
def bvZeroMask (x : BVExpr 64) : BVExpr 64 :=
  .un .not (.un (.arithShiftRightConst 63) (.bin x .or (.bin (.un .not x) .add (.const 1))))

-- `A` where the index `T` is `k`, `B` elsewhere, through a mask: a term has no `if`
def bvSelect {w : Nat} (T : BVExpr 64) (k : Nat) (A B : BVExpr w) : BVExpr w :=
  let M : BVExpr w := .extract 0 w (bvZeroMask (.bin T .xor (.const (BitVec.ofNat 64 k))))
  .bin (.bin A .and M) .or (.bin B .and (.un .not M))

-- the datatype a variable or a constructor is of
def dataOf : Term → Option Nat
  | .var _ (.data d) | .ctor d _ _ => some d
  | _ => none

-- a value of datatype `d` as its constructor's index: a variable of that sort, or a constructor
-- with no arguments
def bvTag (Γ : Ctx) (d : Nat) : Term → Option (BVExpr 64)
  | .var i (.data d') => if d' = d ∧ Γ i = some (.data d) then some (.var i) else none
  | .ctor d' c [] => if d' = d ∧ c < 2 ^ 64 then some (.const (BitVec.ofNat 64 c)) else none
  | _ => none

-- a datatype whose constructors hold nothing, so two values are equal exactly where their
-- indices are
def payloadFree (P : Program) (d : Nat) : Bool :=
  match P.datatypes[d]? with
  | some D => decide (D.ctors.length < 2 ^ 64) && D.ctors.all (·.fields.isEmpty)
  | none => false

mutual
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
    | .match (.int w' _) s arms =>
      if w' = w ∧ w ≤ 64 ∧ arms.length < 2 ^ 64 then
        match dataOf s with
        | some d =>
          match bvTag Γ d s with
          | some T => bvArms Γ w T 0 arms
          | none => none
        | none => none
      else none
    | _ => none

  -- the arms of a `match` from the k-th on, the last taken wherever no earlier one is
  def bvArms (Γ : Ctx) (w : Nat) (T : BVExpr 64) (k : Nat) : List Term → Option (BVExpr w)
    | [] => none
    | [a] => bvTerm Γ w a
    | a :: b :: rest =>
      match bvTerm Γ w a, bvArms Γ w T (k + 1) (b :: rest) with
      | some A, some B => some (bvSelect T k A B)
      | _, _ => none
end

-- the boolean variable `i`, read off the lowest bit of the word it is packed in
def bvBool (i : Nat) : BVLogicalExpr := .literal (.getLsbD (.var i : BVExpr 1) 0)

-- `a < b` at a sort, read as a formula
def bvLt (w : Nat) (signed : Bool) (A B : BVExpr w) : BVLogicalExpr :=
  if signed then
    .gate .xor (.gate .xor (.literal (.getLsbD A (w - 1))) (.literal (.getLsbD B (w - 1))))
      (.literal (.bin A .ult B))
  else .literal (.bin A .ult B)

mutual
  def bvForm (P : Program) (Γ : Ctx) : Term → Option BVLogicalExpr
    | .bool b => some (.const b)
    -- a truth is packed as 0 or 1, so its lowest bit is the truth
    | .var i .bool => if Γ i = some .bool then some (bvBool i) else none
    | .un .not .bool .bool p => (bvForm P Γ p).map .not
    | .ite c t e =>
      match bvForm P Γ c, bvForm P Γ t, bvForm P Γ e with
      | some C, some T, some E => some (.ite C T E)
      | _, _, _ => none
    | .bin .eq .bool .bool p q =>
      match bvForm P Γ p, bvForm P Γ q with
      | some P', some Q => some (.gate .beq P' Q)
      | _, _ => none
    | .bin .eq .bool (.data d) a b =>
      if payloadFree P d then
        match bvTag Γ d a, bvTag Γ d b with
        | some A, some B => some (.literal (.bin A .eq B))
        | _, _ => none
      else none
    | .match .bool s arms =>
      if arms.length < 2 ^ 64 then
        match dataOf s with
        | some d =>
          match bvTag Γ d s with
          | some T => bvFormArms P Γ T 0 arms
          | none => none
        | none => none
      else none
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

  -- the arms of a boolean `match` from the k-th on, the last taken wherever no earlier one is
  def bvFormArms (P : Program) (Γ : Ctx) (T : BVExpr 64) (k : Nat) : List Term → Option BVLogicalExpr
    | [] => none
    | [a] => bvForm P Γ a
    | a :: b :: rest =>
      match bvForm P Γ a, bvFormArms P Γ T (k + 1) (b :: rest) with
      | some A, some B => some (.ite (.literal (.bin T .eq (.const (BitVec.ofNat 64 k)))) A B)
      | _, _ => none
end

-- each datatype variable's index lies below its datatype's constructor count: what an index read
-- off a value always does, and what lets two differing indices decide an equality
def bvRanges (P : Program) (vars : List (Nat × Ty)) : List BVLogicalExpr :=
  vars.filterMap fun (i, ty) =>
    match ty with
    | .data d =>
      match P.datatypes[d]? with
      | some D =>
        if D.ctors.length < 2 ^ 64 then
          some (.literal (.bin (.var i) .ult (.const (BitVec.ofNat 64 D.ctors.length))))
        else none
      | none => none
    | _ => none

-- premises imply the goal
def bvImplies (premises : List BVLogicalExpr) (goal : BVLogicalExpr) : BVLogicalExpr :=
  .gate .or (.not (premises.foldr (.gate .and) (.const true))) goal

-- what a certificate refutes: the premises and every datatype variable's range, without the goal
def bvQuery (P : Program) (vars : List (Nat × Ty)) (Ps : List BVLogicalExpr) (G : BVLogicalExpr) : BVLogicalExpr :=
  .not (bvImplies (bvRanges P vars ++ Ps) G)

end EchoKernel
