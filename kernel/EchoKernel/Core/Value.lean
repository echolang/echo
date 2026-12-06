import EchoKernel.Core.Syntax

/-
what a term evaluates to. an integer is its bit pattern; its width is the term's sort's
-/

namespace EchoKernel

inductive Value where
  | bool (value : Bool)
  | int (bits : Nat)
  | data (ctor : Nat) (fields : List Value)
  deriving Repr, Inhabited

-- written out, because deriving does not reach through the nested list
mutual
  def Value.decEq : (a b : Value) → Decidable (a = b)
    | .bool x, .bool y =>
      if h : x = y then isTrue (h ▸ rfl) else isFalse (fun e => by cases e; exact h rfl)
    | .int x, .int y =>
      if h : x = y then isTrue (h ▸ rfl) else isFalse (fun e => by cases e; exact h rfl)
    | .data c fs, .data d gs =>
      if hc : c = d then
        match Value.decEqList fs gs with
        | isTrue hf => isTrue (by rw [hc, hf])
        | isFalse hf => isFalse (fun e => by cases e; exact hf rfl)
      else isFalse (fun e => by cases e; exact hc rfl)
    | .bool _, .int _ | .bool _, .data _ _ | .int _, .bool _ | .int _, .data _ _
    | .data _ _, .bool _ | .data _ _, .int _ => isFalse (fun e => by cases e)

  def Value.decEqList : (a b : List Value) → Decidable (a = b)
    | [], [] => isTrue rfl
    | x :: xs, y :: ys =>
      match Value.decEq x y, Value.decEqList xs ys with
      | isTrue h, isTrue t => isTrue (by rw [h, t])
      | isFalse h, _ => isFalse (fun e => by cases e; exact h rfl)
      | _, isFalse t => isFalse (fun e => by cases e; exact t rfl)
    | [], _ :: _ | _ :: _, [] => isFalse (fun e => by cases e)
end

instance : DecidableEq Value := Value.decEq

mutual
  -- a value of this sort: a pattern below 2^w, or a constructor of the datatype with typed fields
  def Value.hasTy (P : Program) : Value → Ty → Bool
    | .bool _, .bool => true
    | .int bits, .int w _ => bits < 2 ^ w
    | .data c fields, .data d =>
      match P.ctorFields? d c with
      | some tys => Value.allHaveTy P fields tys
      | none => false
    | _, _ => false

  def Value.allHaveTy (P : Program) : List Value → List Ty → Bool
    | [], [] => true
    | v :: vs, t :: ts => Value.hasTy P v t && Value.allHaveTy P vs ts
    | _, _ => false
end

-- an environment gives each listed variable a value of its sort
def Env := Nat → Value

def Env.wellSorted (P : Program) (ρ : Env) (vars : List (Nat × Ty)) : Prop :=
  ∀ v ∈ vars, Value.hasTy P (ρ v.1) v.2 = true

-- a function body sees only its parameters
def Env.bind (params : List Nat) (values : List Value) : Env :=
  fun i => ((params.zip values).lookup i).getD default

end EchoKernel
