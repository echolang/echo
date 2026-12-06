import EchoKernel.Core.Semantics

/-
a term has at most one value. every rule is chosen by the term's head and, for `ite` and `match`, by
the value of a subterm, so two derivations agree step by step
-/

namespace EchoKernel

mutual
  theorem Eval.det {P : Program} {I : Interp} {ρ : Env} {stk : Stack} {t : Term} {v₁ : Value}
      (h₁ : Eval P I ρ stk t v₁) : ∀ {v₂ : Value}, Eval P I ρ stk t v₂ → v₁ = v₂ :=
    match h₁ with
    | .var => fun h₂ => by cases h₂; rfl
    | .field hs hf => fun h₂ => by
        cases h₂ with
        | field hs' hf' => rw [hs] at hs'; cases hs'; rw [hf] at hf'; exact Option.some.inj hf'
    | .int => fun h₂ => by cases h₂; rfl
    | .bool => fun h₂ => by cases h₂; rfl
    | .ctor a => fun h₂ => by
        cases h₂ with
        | ctor b => rw [EvalList.det a b]
    | .app hf hb ha _ hbody => fun h₂ => by
        cases h₂ with
        | app hf' hb' ha' _ hbody' =>
          rw [hf] at hf'; cases hf'; rw [hb] at hb'; cases hb'; cases EvalList.det ha ha'
          exact Eval.det hbody hbody'
        | opaqueApp hf' hb' _ => rw [hf] at hf'; cases hf'; rw [hb] at hb'; cases hb'
    | .opaqueApp hf hb ha => fun h₂ => by
        cases h₂ with
        | app hf' hb' _ _ _ => rw [hf] at hf'; cases hf'; rw [hb] at hb'; cases hb'
        | opaqueApp _ _ ha' => cases EvalList.det ha ha'; rfl
    | .matchArm hs ha h => fun h₂ => by
        cases h₂ with
        | matchArm hs' ha' h' =>
          cases Eval.det hs hs'; rw [ha] at ha'; cases ha'; exact Eval.det h h'
    | .iteTrue ht h => fun h₂ => by
        cases h₂ with
        | iteTrue _ h' => exact Eval.det h h'
        | iteFalse ht' _ => cases Eval.det ht ht'
    | .iteFalse ht h => fun h₂ => by
        cases h₂ with
        | iteTrue ht' _ => cases Eval.det ht ht'
        | iteFalse _ h' => exact Eval.det h h'
    | .un ha e => fun h₂ => by
        cases h₂ with
        | un ha' e' => cases Eval.det ha ha'; rw [e] at e'; exact Option.some.inj e'
    | .bin ha hb e => fun h₂ => by
        cases h₂ with
        | bin ha' hb' e' =>
          cases Eval.det ha ha'; cases Eval.det hb hb'; rw [e] at e'; exact Option.some.inj e'

  theorem EvalList.det {P : Program} {I : Interp} {ρ : Env} {stk : Stack} {ts : List Term}
      {vs₁ : List Value} (h₁ : EvalList P I ρ stk ts vs₁) :
      ∀ {vs₂ : List Value}, EvalList P I ρ stk ts vs₂ → vs₁ = vs₂ :=
    match h₁ with
    | .nil => fun h₂ => by cases h₂; rfl
    | .cons h t => fun h₂ => by
        cases h₂ with
        | cons h' t' => rw [Eval.det h h', EvalList.det t t']
end

-- a `stop` never has a value, so a claim that reaches one does not hold
theorem Eval.stop_none {P : Program} {I : Interp} {ρ : Env} {stk : Stack} {ty : Ty} {v : Value} :
    ¬ Eval P I ρ stk (.stop ty) v := by
  intro h; cases h

end EchoKernel
