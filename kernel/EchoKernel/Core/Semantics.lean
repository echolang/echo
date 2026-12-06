import EchoKernel.Core.Bits
import EchoKernel.Core.Value

/-
what a term means: the one semantics of Echo Core. strict and big-step, so a term is defined exactly
when it evaluates. an undefined `/ % << >>`, a `stop` and a call that never returns have no value,
which is what a release build leaves undefined and a debug build stops on
-/

namespace EchoKernel

-- what the program leaves open, so every theorem holds for every choice of it
structure Interp where
  opaqueFn : Nat → List Value → Value

def partialOp (defined : Bool) (natural : Nat) : Option Value :=
  if defined then some (.int natural) else none

def applyUn (op : Op) (ty argTy : Ty) : Value → Option Value
  | .int a =>
    match op with
    | .neg => some (.int (Bits.neg ty.width a))
    | .bitNot => some (.int (Bits.bitNot ty.width a))
    | .cast => some (.int (Bits.cast argTy.signed argTy.width ty.width a))
    | _ => none
  | .bool b =>
    match op with
    | .not => some (.bool !b)
    | .cast => some (.int (if b then 1 % 2 ^ ty.width else 0))
    | _ => none
  | .data _ _ => none

def applyBin (op : Op) (ty argTy : Ty) : Value → Value → Option Value
  | .int a, .int b =>
    let w := ty.width
    let s := ty.signed
    match op with
    | .add => some (.int (Bits.add w a b))
    | .sub => some (.int (Bits.sub w a b))
    | .mul => some (.int (Bits.mul w a b))
    | .bitAnd => some (.int (Bits.bitAnd w a b))
    | .bitOr => some (.int (Bits.bitOr w a b))
    | .bitXor => some (.int (Bits.bitXor w a b))
    | .div => partialOp (Bits.divDefined s w a b) (Bits.div s w a b)
    | .rem => partialOp (Bits.divDefined s w a b) (Bits.rem s w a b)
    | .shl => partialOp (Bits.shiftDefined w b) (Bits.shl w a b)
    | .shr => partialOp (Bits.shiftDefined w b) (Bits.shr s w a b)
    | .eq => some (.bool (a == b))
    | .lt => some (.bool (Bits.lt argTy.signed argTy.width a b))
    | .le => some (.bool (Bits.le argTy.signed argTy.width a b))
    | _ => none
  | va, vb =>
    match op with
    | .eq => some (.bool (decide (va = vb)))
    | _ => none

-- the fields of every enclosing match arm, innermost first
abbrev Stack := List (List Value)

mutual
  inductive Eval (P : Program) (I : Interp) : Env → Stack → Term → Value → Prop
    | var : Eval P I ρ stk (.var i ty) (ρ i)
    | field : stk[depth]? = some fields → fields[index]? = some v →
        Eval P I ρ stk (.field depth index ty) v
    | int : Eval P I ρ stk (.int ty bits) (.int (bits % 2 ^ ty.width))
    | bool : Eval P I ρ stk (.bool b) (.bool b)
    | ctor : EvalList P I ρ stk args vs → Eval P I ρ stk (.ctor d c args) (.data c vs)
    -- a body sees its parameters and nothing of the caller
    | app : P.functions[fn]? = some F → F.body = some body → EvalList P I ρ stk args vs →
        vs.length = F.params.length → Eval P I (Env.bind (F.params.map (·.1)) vs) [] body v →
        Eval P I ρ stk (.app fn ty args) v
    | opaqueApp : P.functions[fn]? = some F → F.body = none → EvalList P I ρ stk args vs →
        Eval P I ρ stk (.app fn ty args) (I.opaqueFn fn vs)
    -- only the arm taken has to be defined
    | matchArm : Eval P I ρ stk s (.data c fields) → arms[c]? = some arm →
        Eval P I ρ (fields :: stk) arm v → Eval P I ρ stk (.match ty s arms) v
    | iteTrue : Eval P I ρ stk test (.bool true) → Eval P I ρ stk t v →
        Eval P I ρ stk (.ite test t e) v
    | iteFalse : Eval P I ρ stk test (.bool false) → Eval P I ρ stk e v →
        Eval P I ρ stk (.ite test t e) v
    | un : Eval P I ρ stk a va → applyUn op ty argTy va = some v →
        Eval P I ρ stk (.un op ty argTy a) v
    | bin : Eval P I ρ stk a va → Eval P I ρ stk b vb → applyBin op ty argTy va vb = some v →
        Eval P I ρ stk (.bin op ty argTy a b) v

  inductive EvalList (P : Program) (I : Interp) : Env → Stack → List Term → List Value → Prop
    | nil : EvalList P I ρ stk [] []
    | cons : Eval P I ρ stk t v → EvalList P I ρ stk ts vs →
        EvalList P I ρ stk (t :: ts) (v :: vs)
end

-- a term at the top of a law has no enclosing match
def Defined (P : Program) (I : Interp) (ρ : Env) (t : Term) : Prop := ∃ v, Eval P I ρ [] t v

def Truth (P : Program) (I : Interp) (ρ : Env) (t : Term) : Prop := Eval P I ρ [] t (.bool true)

end EchoKernel
