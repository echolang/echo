import EchoKernel.Core.Typing
import Init.Grind.Ring.CommSolver

/-
`+ - *` over one width, read as a polynomial for Lean's verified ring normalizer. two terms with one
normal form over the integers are equal in every commutative ring, so at every width: integer
`+ - *` wrap, and the ring of n-bit vectors is one
-/

namespace EchoKernel
open Lean.Grind

def ringExpr (Γ : Ctx) (w : Nat) : Term → Option CommRing.Expr
  | .var i (.int w' s) => if Γ i = some (.int w' s) ∧ w' = w then some (.var i) else none
  | .int (.int w' _) n => if w' = w then some (.natCast n) else none
  | .bin op (.int w' _) (.int w'' _) a b =>
    if w' = w ∧ w'' = w then
      match ringExpr Γ w a, ringExpr Γ w b with
      | some A, some B =>
        match op with
        | .add => some (.add A B)
        | .sub => some (.sub A B)
        | .mul => some (.mul A B)
        | _ => none
      | _, _ => none
    else none
  | .un .neg (.int w' _) (.int w'' _) a =>
    if w' = w ∧ w'' = w then (ringExpr Γ w a).map .neg else none
  | _ => none

end EchoKernel
