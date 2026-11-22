import EchoKernel.Core.Bits
import EchoKernel.Core.Semantics

/-
the sorts terms have, checked rather than trusted. `Γ` gives each variable's sort, `Δ` the field
sorts of each enclosing match arm. a well-typed term evaluates to a value of its sort: that is what
lets a proof instantiate a law with a term in place of a variable
-/

namespace EchoKernel

def unTyOk : Op → Ty → Ty → Bool
  | .neg, .int w s, .int w' s' => w == w' && s == s'
  | .bitNot, .int w s, .int w' s' => w == w' && s == s'
  | .cast, .int _ _, .int _ _ => true
  | .cast, .int _ _, .bool => true
  | .not, .bool, .bool => true
  | _, _, _ => false

def binTyOk : Op → Ty → Ty → Bool
  | .add, .int w s, argTy | .sub, .int w s, argTy | .mul, .int w s, argTy
  | .bitAnd, .int w s, argTy | .bitOr, .int w s, argTy | .bitXor, .int w s, argTy
  | .div, .int w s, argTy | .rem, .int w s, argTy | .shl, .int w s, argTy
  | .shr, .int w s, argTy => argTy == .int w s
  | .eq, .bool, _ => true
  | .lt, .bool, .int _ _ => true
  | .le, .bool, .int _ _ => true
  | _, _, _ => false

abbrev Ctx := Nat → Option Ty

def paramCtx (params : List (Nat × Ty)) : Ctx := fun i => params.lookup i

mutual
  def typeOf (P : Program) (Γ : Ctx) : List (List Ty) → Term → Option Ty
    | _, .var i ty => if Γ i = some ty then some ty else none
    | Δ, .field d i ty => if (Δ[d]? >>= (·[i]?)) = some ty then some ty else none
    | _, .int ty _ =>
      match ty with
      | .int .. => some ty
      | _ => none
    | _, .bool _ => some .bool
    | Δ, .ctor d c args =>
      match P.ctorFields? d c with
      | some tys => if typeOfList P Γ Δ args = some tys then some (.data d) else none
      | none => none
    | Δ, .app fn ty args =>
      match P.functions[fn]? with
      | some F =>
        if typeOfList P Γ Δ args = some (F.params.map (·.2)) ∧ F.result = ty then some ty else none
      | none => none
    | Δ, .match ty s arms =>
      match typeOf P Γ Δ s with
      | some (.data d) =>
        match P.datatypes[d]? with
        | some D => if armsTyped P Γ Δ D.ctors arms ty then some ty else none
        | none => none
      | _ => none
    | Δ, .ite c t e =>
      match typeOf P Γ Δ c, typeOf P Γ Δ t, typeOf P Γ Δ e with
      | some .bool, some τ, some τ' => if τ = τ' then some τ else none
      | _, _, _ => none
    | Δ, .un op ty argTy a =>
      if typeOf P Γ Δ a = some argTy ∧ unTyOk op ty argTy then some ty else none
    | Δ, .bin op ty argTy a b =>
      if typeOf P Γ Δ a = some argTy ∧ typeOf P Γ Δ b = some argTy ∧ binTyOk op ty argTy then some ty
      else none
    | _, .stop ty => some ty

  def typeOfList (P : Program) (Γ : Ctx) : List (List Ty) → List Term → Option (List Ty)
    | _, [] => some []
    | Δ, t :: ts =>
      match typeOf P Γ Δ t, typeOfList P Γ Δ ts with
      | some τ, some τs => some (τ :: τs)
      | _, _ => none

  -- one arm per constructor, each of the match's sort with that constructor's fields in scope
  def armsTyped (P : Program) (Γ : Ctx) : List (List Ty) → List Constructor → List Term → Ty → Bool
    | _, [], [], _ => true
    | Δ, c :: cs, a :: as, ty => typeOf P Γ (c.fields :: Δ) a == some ty && armsTyped P Γ Δ cs as ty
    | _, _, _, _ => false
end

-- every body has its function's result sort, over its parameters and nothing else
def Program.wellTyped (P : Program) : Bool :=
  P.functions.all fun F =>
    match F.body with
    | some body => typeOf P (paramCtx F.params) [] body == some F.result
    | none => true

-- an opaque function answers with a value of its result sort; the program says nothing else of it
def Interp.WellTyped (P : Program) (I : Interp) : Prop :=
  ∀ fn F vs, P.functions[fn]? = some F → F.body = none →
    Value.allHaveTy P vs (F.params.map (·.2)) = true → Value.hasTy P (I.opaqueFn fn vs) F.result = true

def Env.typed (P : Program) (Γ : Ctx) (ρ : Env) : Prop :=
  ∀ i τ, Γ i = some τ → Value.hasTy P (ρ i) τ = true

def Stack.typed (P : Program) (stk : Stack) (Δ : List (List Ty)) : Prop :=
  ∀ (d : Nat) (fs : List Value) (tys : List Ty), stk[d]? = some fs → Δ[d]? = some tys →
    Value.allHaveTy P fs tys = true

theorem Value.allHaveTy_get {P : Program} :
    ∀ {vs : List Value} {tys : List Ty}, Value.allHaveTy P vs tys = true →
      ∀ {i : Nat} {v : Value} {τ : Ty}, vs[i]? = some v → tys[i]? = some τ → Value.hasTy P v τ = true
  | [], [], _, _, _, _, hv, _ => by simp at hv
  | v :: vs, τ :: tys, h, i, w, σ, hv, ht => by
    simp only [Value.allHaveTy, Bool.and_eq_true] at h
    cases i with
    | zero => simp at hv ht; subst hv; subst ht; exact h.1
    | succ j => simp at hv ht; exact Value.allHaveTy_get h.2 hv ht
  | [], _ :: _, h, _, _, _, _, _ => by simp [Value.allHaveTy] at h
  | _ :: _, [], h, _, _, _, _, _ => by simp [Value.allHaveTy] at h

theorem Value.allHaveTy_length {P : Program} :
    ∀ {vs : List Value} {tys : List Ty}, Value.allHaveTy P vs tys = true → vs.length = tys.length
  | [], [], _ => rfl
  | _ :: vs, _ :: tys, h => by
    simp only [Value.allHaveTy, Bool.and_eq_true] at h
    simp [Value.allHaveTy_length h.2]
  | [], _ :: _, h => by simp [Value.allHaveTy] at h
  | _ :: _, [], h => by simp [Value.allHaveTy] at h

-- a function body's parameters, bound from arguments of the declared sorts
theorem Env.bind_typed {P : Program} :
    ∀ {params : List (Nat × Ty)} {vs : List Value}, Value.allHaveTy P vs (params.map (·.2)) = true →
      Env.typed P (paramCtx params) (Env.bind (params.map (·.1)) vs)
  | [], [], _ => by intro i τ h; simp [paramCtx] at h
  | (x, τx) :: params, v :: vs, h => by
    simp only [List.map, Value.allHaveTy, Bool.and_eq_true] at h
    intro i τ hi
    simp only [paramCtx, List.lookup] at hi
    simp only [Env.bind, List.map, List.zip_cons_cons, List.lookup]
    by_cases hx : i = x
    · subst hx; simp at hi ⊢; subst hi; exact h.1
    · have hx' : (i == x) = false := by simpa using hx
      simp only [hx'] at hi ⊢
      exact Env.bind_typed h.2 i τ hi
  | [], _ :: _, h => by simp [Value.allHaveTy] at h
  | _ :: _, [], h => by simp [Value.allHaveTy] at h

theorem armsTyped_get {P : Program} {Γ : Ctx} {Δ : List (List Ty)} {ty : Ty} :
    ∀ {ctors : List Constructor} {arms : List Term}, armsTyped P Γ Δ ctors arms ty = true →
      ∀ {c : Nat} {arm : Term}, arms[c]? = some arm →
        ∃ C, ctors[c]? = some C ∧ typeOf P Γ (C.fields :: Δ) arm = some ty
  | [], [], _, _, _, ha => by simp at ha
  | C :: cs, a :: as, h, c, arm, ha => by
    simp only [armsTyped, Bool.and_eq_true, beq_iff_eq] at h
    cases c with
    | zero => simp at ha; subst ha; exact ⟨C, rfl, h.1⟩
    | succ j => simp at ha ⊢; exact armsTyped_get h.2 ha
  | [], _ :: _, h, _, _, _ => by simp [armsTyped] at h
  | _ :: _, [], h, _, _, _ => by simp [armsTyped] at h

theorem applyUn_typed {P : Program} {op : Op} {ty argTy : Ty} {va v : Value}
    (hok : unTyOk op ty argTy = true) (h : applyUn op ty argTy va = some v) : Value.hasTy P v ty = true := by
  cases va with
  | data c fs => cases op <;> simp [applyUn] at h
  | int a =>
    cases op <;> cases ty <;> cases argTy <;> simp [unTyOk] at hok <;> simp [applyUn] at h <;> subst h <;>
      simp [Value.hasTy, Ty.width, Bits.neg, Bits.bitNot, Bits.cast, BitVec.isLt] <;>
      split <;> first | exact BitVec.isLt _ | exact Nat.mod_lt _ (Nat.two_pow_pos _)
  | bool b =>
    cases op <;> cases ty <;> cases argTy <;> simp [unTyOk] at hok <;> simp [applyUn] at h <;> subst h <;>
      simp [Value.hasTy, Ty.width] <;> split <;> simp [Nat.mod_lt, Nat.two_pow_pos]

theorem applyBin_typed {P : Program} {op : Op} {ty argTy : Ty} {va vb v : Value}
    (hok : binTyOk op ty argTy = true) (h : applyBin op ty argTy va vb = some v) :
    Value.hasTy P v ty = true := by
  cases va <;> cases vb <;> cases op <;> cases ty <;> simp [binTyOk] at hok <;> simp [applyBin, partialOp] at h
  all_goals (try obtain ⟨_, rfl⟩ := h)
  all_goals (try subst h)
  all_goals (simp [Value.hasTy, Ty.width, Bits.add, Bits.sub, Bits.mul, Bits.bitAnd, Bits.bitOr, Bits.bitXor,
    Bits.div, Bits.rem, Bits.shl, Bits.shr, BitVec.isLt])
  all_goals (split <;> exact decide_eq_true (BitVec.isLt _))

end EchoKernel
