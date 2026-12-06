import EchoKernel.Core.Semantics

/-
an evaluator the checker runs, proven to agree with `Eval`. it answers for every `Interp` at once, so
it gives up (`none`) on an opaque call, whose value the program leaves open, and when it runs out of
fuel
-/

namespace EchoKernel

mutual
  def evalTerm (P : Program) : Nat → Env → Stack → Term → Option Value
    | 0, _, _, _ => none
    | fuel + 1, ρ, stk, t =>
      match t with
      | .var i _ => some (ρ i)
      | .field depth index _ =>
        match stk[depth]? with
        | some fields => fields[index]?
        | none => none
      | .int ty bits => some (.int (bits % 2 ^ ty.width))
      | .bool b => some (.bool b)
      | .ctor _ c args =>
        match evalTerms P fuel ρ stk args with
        | some vs => some (.data c vs)
        | none => none
      | .app fn _ args =>
        match P.functions[fn]? with
        | some F =>
          match F.body, evalTerms P fuel ρ stk args with
          | some body, some vs =>
            if vs.length = F.params.length then
              evalTerm P fuel (Env.bind (F.params.map (·.1)) vs) [] body
            else none
          | _, _ => none
        | none => none
      | .match _ s arms =>
        match evalTerm P fuel ρ stk s with
        | some (.data c fields) =>
          match arms[c]? with
          | some arm => evalTerm P fuel ρ (fields :: stk) arm
          | none => none
        | _ => none
      | .ite test t e =>
        match evalTerm P fuel ρ stk test with
        | some (.bool true) => evalTerm P fuel ρ stk t
        | some (.bool false) => evalTerm P fuel ρ stk e
        | _ => none
      | .un op ty argTy a =>
        match evalTerm P fuel ρ stk a with
        | some va => applyUn op ty argTy va
        | none => none
      | .bin op ty argTy a b =>
        match evalTerm P fuel ρ stk a, evalTerm P fuel ρ stk b with
        | some va, some vb => applyBin op ty argTy va vb
        | _, _ => none
      | .stop _ => none

  def evalTerms (P : Program) : Nat → Env → Stack → List Term → Option (List Value)
    | 0, _, _, _ => none
    | _ + 1, _, _, [] => some []
    | fuel + 1, ρ, stk, t :: ts =>
      match evalTerm P fuel ρ stk t, evalTerms P fuel ρ stk ts with
      | some v, some vs => some (v :: vs)
      | _, _ => none
end

mutual
  theorem evalTerm_sound {P : Program} (I : Interp) :
      ∀ (fuel : Nat) (ρ : Env) (stk : Stack) (t : Term) (v : Value),
        evalTerm P fuel ρ stk t = some v → Eval P I ρ stk t v
    | 0, _, _, _, _, h => by simp [evalTerm] at h
    | fuel + 1, ρ, stk, t, v, h => by
      cases t with
      | var i ty => simp [evalTerm] at h; subst h; exact .var
      | field depth index ty =>
        simp only [evalTerm] at h
        split at h
        · rename_i fields hf; exact .field hf h
        · cases h
      | int ty bits => simp [evalTerm] at h; subst h; exact .int
      | bool b => simp [evalTerm] at h; subst h; exact .bool
      | ctor d c args =>
        simp only [evalTerm] at h
        split at h
        · rename_i vs hvs; cases h; exact .ctor (evalTerms_sound I fuel ρ stk args vs hvs)
        · cases h
      | app fn ty args =>
        simp only [evalTerm] at h
        split at h
        · rename_i F hF
          split at h
          · rename_i body vs hb hvs
            split at h
            · rename_i hl
              exact .app hF hb (evalTerms_sound I fuel ρ stk args vs hvs) hl
                (evalTerm_sound I fuel _ [] body v h)
            · cases h
          · cases h
        · cases h
      | «match» ty s arms =>
        simp only [evalTerm] at h
        split at h
        · rename_i c fields hs
          split at h
          · rename_i arm ha
            exact .matchArm (evalTerm_sound I fuel ρ stk s _ hs) ha
              (evalTerm_sound I fuel ρ (fields :: stk) arm v h)
          · cases h
        · cases h
      | ite test t e =>
        simp only [evalTerm] at h
        split at h
        · rename_i ht
          exact .iteTrue (evalTerm_sound I fuel ρ stk test _ ht) (evalTerm_sound I fuel ρ stk t v h)
        · rename_i ht
          exact .iteFalse (evalTerm_sound I fuel ρ stk test _ ht) (evalTerm_sound I fuel ρ stk e v h)
        · cases h
      | un op ty argTy a =>
        simp only [evalTerm] at h
        split at h
        · rename_i va ha; exact .un (evalTerm_sound I fuel ρ stk a va ha) h
        · cases h
      | bin op ty argTy a b =>
        simp only [evalTerm] at h
        split at h
        · rename_i va vb ha hb
          exact .bin (evalTerm_sound I fuel ρ stk a va ha) (evalTerm_sound I fuel ρ stk b vb hb) h
        · cases h
      | stop ty => simp [evalTerm] at h

  theorem evalTerms_sound {P : Program} (I : Interp) :
      ∀ (fuel : Nat) (ρ : Env) (stk : Stack) (ts : List Term) (vs : List Value),
        evalTerms P fuel ρ stk ts = some vs → EvalList P I ρ stk ts vs
    | 0, _, _, _, _, h => by simp [evalTerms] at h
    | _ + 1, _, _, [], vs, h => by simp [evalTerms] at h; subst h; exact .nil
    | fuel + 1, ρ, stk, t :: ts, vs, h => by
      simp only [evalTerms] at h
      split at h
      · rename_i v rest hv hrest
        cases h
        exact .cons (evalTerm_sound I fuel ρ stk t v hv) (evalTerms_sound I fuel ρ stk ts rest hrest)
      · cases h
end

end EchoKernel
