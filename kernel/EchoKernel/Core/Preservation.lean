import EchoKernel.Core.Typing

/-
a well-typed term evaluates only to values of its sort, given that the variables, the enclosing
fields, every function body and every opaque function keep to theirs
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

theorem Program.body_typed (hP : P.wellTyped = true) {fn : Nat} {F : Function} {body : Term}
    (hf : P.functions[fn]? = some F) (hb : F.body = some body) :
    typeOf P (paramCtx F.params) [] body = some F.result := by
  have hmem := List.mem_of_getElem? hf
  have := List.all_eq_true.mp hP F hmem
  simp only [hb, beq_iff_eq] at this
  exact this

theorem Stack.typed_nil : Stack.typed P [] [] := by
  intro d fs tys hs; simp at hs

theorem Stack.typed_push {stk : Stack} {Δ : List (List Ty)} {fields : List Value} {tys : List Ty}
    (hs : Stack.typed P stk Δ) (hf : Value.allHaveTy P fields tys = true) :
    Stack.typed P (fields :: stk) (tys :: Δ) := by
  intro d fs ts hfs hts
  cases d with
  | zero => simp at hfs hts; subst hfs; subst hts; exact hf
  | succ d => simp at hfs hts; exact hs d fs ts hfs hts

mutual
  theorem Eval.typed (hP : P.wellTyped = true) (hI : I.WellTyped P) {ρ : Env} {stk : Stack} {t : Term}
      {v : Value} (h : Eval P I ρ stk t v) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {τ : Ty}, Env.typed P Γ ρ → Stack.typed P stk Δ →
        typeOf P Γ Δ t = some τ → Value.hasTy P v τ = true :=
    match h with
    | .var => fun hρ _ ht => by
        simp only [typeOf] at ht
        split at ht
        · cases ht; exact hρ _ _ (by assumption)
        · cases ht
    | .field hs hf => fun _ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i hty
          cases ht
          obtain ⟨tys, hd, hty⟩ := Option.bind_eq_some_iff.mp hty
          exact Value.allHaveTy_get (hstk _ _ _ hs hd) hf hty
        · cases ht
    | .int => fun _ _ ht => by
        simp only [typeOf] at ht
        split at ht
        · cases ht
          simp only [Value.hasTy, Ty.width]
          exact decide_eq_true (Nat.mod_lt _ (Nat.two_pow_pos _))
        · cases ht
    | .bool => fun _ _ ht => by simp only [typeOf] at ht; cases ht; rfl
    | .ctor ha => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i tys hfields
          split at ht
          · rename_i hargs
            cases ht
            simp only [Value.hasTy, hfields]
            exact EvalList.typed hP hI ha hρ hstk hargs
          · cases ht
        · cases ht
    | .app hf hb ha hl hbody => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i F' hF'
          rw [hf] at hF'; cases hF'
          split at ht
          · rename_i hcond
            cases ht
            have hvs := EvalList.typed hP hI ha hρ hstk hcond.1
            rw [← hcond.2]
            exact Eval.typed hP hI hbody (Env.bind_typed hvs) Stack.typed_nil (Program.body_typed hP hf hb)
          · cases ht
        · cases ht
    | .opaqueApp hf hb ha => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i F' hF'
          rw [hf] at hF'; cases hF'
          split at ht
          · rename_i hcond
            cases ht
            rw [← hcond.2]
            exact hI _ _ _ hf hb (EvalList.typed hP hI ha hρ hstk hcond.1)
          · cases ht
        · cases ht
    | .matchArm (c := c) hs ha harm => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i d hsd
          split at ht
          · rename_i D hD
            split at ht
            · rename_i harms
              cases ht
              have hsv := Eval.typed hP hI hs hρ hstk hsd
              obtain ⟨C, hC, harm_ty⟩ := armsTyped_get harms ha
              have hcf : P.ctorFields? d c = some C.fields := by simp [Program.ctorFields?, hD, hC]
              simp only [Value.hasTy, hcf] at hsv
              exact Eval.typed hP hI harm hρ (Stack.typed_push hstk hsv) harm_ty
            · cases ht
          · cases ht
        · cases ht
    | .iteTrue htest hthen => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i τ₁ τ₂ _ h₁ _
          split at ht
          · cases ht; exact Eval.typed hP hI hthen hρ hstk h₁
          · cases ht
        · cases ht
    | .iteFalse htest helse => fun hρ hstk ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i τ₁ τ₂ _ _ h₂
          split at ht
          · rename_i heq; cases ht; subst heq; exact Eval.typed hP hI helse hρ hstk h₂
          · cases ht
        · cases ht
    | .un _ e => fun _ _ ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i hcond; cases ht; exact applyUn_typed hcond.2 e
        · cases ht
    | .bin _ _ e => fun _ _ ht => by
        simp only [typeOf] at ht
        split at ht
        · rename_i hcond; cases ht; exact applyBin_typed hcond.2.2 e
        · cases ht

  theorem EvalList.typed (hP : P.wellTyped = true) (hI : I.WellTyped P) {ρ : Env} {stk : Stack}
      {ts : List Term} {vs : List Value} (h : EvalList P I ρ stk ts vs) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {τs : List Ty}, Env.typed P Γ ρ → Stack.typed P stk Δ →
        typeOfList P Γ Δ ts = some τs → Value.allHaveTy P vs τs = true :=
    match h with
    | .nil => fun _ _ ht => by simp only [typeOfList] at ht; cases ht; rfl
    | .cons hv hvs => fun hρ hstk ht => by
        simp only [typeOfList] at ht
        split at ht
        · rename_i τ τs' h₁ h₂
          cases ht
          simp only [Value.allHaveTy, Bool.and_eq_true]
          exact ⟨Eval.typed hP hI hv hρ hstk h₁, EvalList.typed hP hI hvs hρ hstk h₂⟩
        · cases ht
end

end EchoKernel
