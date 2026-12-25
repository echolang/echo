import EchoKernel.Core.Typing

/-
which sorts have a value. `Interp.WellTyped` asks every function with no body for an answer of its
result sort, so where such a sort has none there is no reading at all, and a theorem about every
reading says nothing. a program is checked only where each has one, and `Program.inhabited_interp`
says that a reading exists then

a value is found in rounds: each gives every datatype without one the first constructor whose fields
all have one, until a round finds nothing new. `sortValue_complete` says that this finds one wherever
there is one, so what is refused has no value
-/

namespace EchoKernel

-- a value of a sort, read off a table holding at most one for each datatype
def Ty.valueIn (T : Array (Option Value)) : Ty → Option Value
  | .bool => some (.bool false)
  | .int _ _ => some (.int 0)
  | .data d => T[d]?.join

-- the first constructor whose fields all have a value, over them
def valueOfCtors (T : Array (Option Value)) : Nat → List Constructor → Option Value
  | _, [] => none
  | c, C :: cs =>
    match C.fields.mapM (Ty.valueIn T) with
    | some vs => some (.data c vs)
    | none => valueOfCtors T (c + 1) cs

def Program.valueRound (P : Program) (T : Array (Option Value)) : Array (Option Value) :=
  P.datatypes.toArray.mapIdx fun d D =>
    match T[d]?.join with
    | some v => some v
    | none => valueOfCtors T 0 D.ctors

-- a datatype `T'` has a value of and `T` none
def Program.valueFound (P : Program) (T T' : Array (Option Value)) : Bool :=
  (List.range P.datatypes.length).any fun d => T[d]?.join.isNone && T'[d]?.join.isSome

def Program.valuesFrom (P : Program) : Nat → Array (Option Value) → Array (Option Value)
  | 0, T => T
  | n + 1, T =>
    let next := P.valueRound T
    if P.valueFound T next then P.valuesFrom n next else T

-- a value of each datatype that has one
def Program.values (P : Program) : Array (Option Value) := P.valuesFrom (P.datatypes.length + 1) #[]

def Program.sortValue (P : Program) (τ : Ty) : Option Value := τ.valueIn P.values

-- every datatype has a value, and so has what each function with no body answers
def Program.inhabited (P : Program) : Bool :=
  let T := P.values
  (List.range P.datatypes.length).all (fun d => (Ty.valueIn T (.data d)).isSome) &&
    P.functions.all fun F => F.body.isSome || (F.result.valueIn T).isSome

-- a sort of the program: one naming a datatype names one there is
def Ty.known (P : Program) : Ty → Bool
  | .data d => d < P.datatypes.length
  | _ => true

section
variable {P : Program}

-- every entry is a value of its datatype
def ValuesTyped (P : Program) (T : Array (Option Value)) : Prop :=
  ∀ d v, T[d]?.join = some v → Value.hasTy P v (.data d) = true

theorem Ty.valueIn_typed {T : Array (Option Value)} (hT : ValuesTyped P T) :
    ∀ {τ : Ty} {v : Value}, τ.valueIn T = some v → Value.hasTy P v τ = true
  | .bool, _, h => by simp only [Ty.valueIn, Option.some.injEq] at h; subst h; rfl
  | .int _ _, _, h => by
    simp only [Ty.valueIn, Option.some.injEq] at h; subst h; simp [Value.hasTy, Nat.two_pow_pos]
  | .data d, v, h => hT d v h

theorem valuesIn_typed {T : Array (Option Value)} (hT : ValuesTyped P T) :
    ∀ {tys : List Ty} {vs : List Value}, tys.mapM (Ty.valueIn T) = some vs → Value.allHaveTy P vs tys = true
  | [], vs, h => by simp at h; subst h; rfl
  | τ :: tys, vs, h => by
    simp only [List.mapM_cons, Option.pure_def, Option.bind_eq_bind, Option.bind_eq_some_iff,
      Option.some.injEq] at h
    obtain ⟨v, hv, ws, hws, rfl⟩ := h
    simp only [Value.allHaveTy, Bool.and_eq_true]
    exact ⟨Ty.valueIn_typed hT hv, valuesIn_typed hT hws⟩

theorem valueOfCtors_typed {T : Array (Option Value)} (hT : ValuesTyped P T) {d : Nat} {D : Datatype}
    (hD : P.datatypes[d]? = some D) :
    ∀ (cs : List Constructor) (c : Nat) (v : Value), (∀ j C, cs[j]? = some C → D.ctors[c + j]? = some C) →
      valueOfCtors T c cs = some v → Value.hasTy P v (.data d) = true
  | [], _, _, _, h => by simp [valueOfCtors] at h
  | C :: cs, c, v, hin, h => by
    simp only [valueOfCtors] at h
    split at h
    · rename_i vs hvs
      cases h
      have hC : D.ctors[c]? = some C := by simpa using hin 0 C (by simp)
      simp only [Value.hasTy, Program.ctorFields?, hD, Option.bind_eq_bind, Option.bind_some, hC, Option.map_some]
      exact valuesIn_typed hT hvs
    · refine valueOfCtors_typed hT hD cs (c + 1) v (fun j C' hj => ?_) h
      have := hin (j + 1) C' (by simpa using hj)
      rwa [show c + 1 + j = c + (j + 1) by omega]

theorem Program.valueRound_get (P : Program) (T : Array (Option Value)) (d : Nat) :
    (P.valueRound T)[d]?.join = (P.datatypes[d]?.bind fun D => match T[d]?.join with
      | some v => some v
      | none => valueOfCtors T 0 D.ctors) := by
  simp only [Program.valueRound, Array.getElem?_mapIdx, List.getElem?_toArray]
  cases P.datatypes[d]? <;> rfl

theorem Program.valueRound_typed {T : Array (Option Value)} (hT : ValuesTyped P T) :
    ValuesTyped P (P.valueRound T) := by
  intro d v h
  rw [Program.valueRound_get] at h
  cases hD : P.datatypes[d]? with
  | none => simp [hD] at h
  | some D =>
    simp only [hD, Option.bind_some] at h
    split at h
    · rename_i w hw; cases h; exact hT d _ hw
    · exact valueOfCtors_typed hT hD D.ctors 0 v (fun j C hj => by simpa using hj) h

theorem Program.valuesFrom_typed : ∀ (n : Nat) {T : Array (Option Value)}, ValuesTyped P T →
    ValuesTyped P (P.valuesFrom n T)
  | 0, _, hT => hT
  | n + 1, T, hT => by
    simp only [Program.valuesFrom]
    split
    · exact Program.valuesFrom_typed n (Program.valueRound_typed hT)
    · exact hT

theorem Program.values_typed : ValuesTyped P P.values :=
  Program.valuesFrom_typed _ (fun d v h => by simp at h)

-- what is found is a value of the sort
theorem Program.sortValue_typed {τ : Ty} {v : Value} (h : P.sortValue τ = some v) : Value.hasTy P v τ = true :=
  Ty.valueIn_typed Program.values_typed h

-- no datatype without an entry has a constructor whose fields all have one
def ValuesClosed (P : Program) (T : Array (Option Value)) : Prop :=
  ∀ (d : Nat) (D : Datatype), P.datatypes[d]? = some D → T[d]?.join = none → valueOfCtors T 0 D.ctors = none

theorem countP_lt {α : Type} {p q : α → Bool} : ∀ {l : List α}, (∀ a ∈ l, q a = true → p a = true) →
    (∃ a ∈ l, p a = true ∧ q a = false) → l.countP q < l.countP p
  | [], _, h => by obtain ⟨_, h, _⟩ := h; cases h
  | a :: l, himp, h => by
    have hle : l.countP q ≤ l.countP p := List.countP_mono_left fun x hx => himp x (List.mem_cons_of_mem _ hx)
    obtain ⟨x, hx, hp, hq⟩ := h
    rw [List.countP_cons, List.countP_cons]
    rcases List.mem_cons.mp hx with rfl | hx
    · simp [hp, hq]; omega
    · have := countP_lt (p := p) (q := q) (fun y hy => himp y (List.mem_cons_of_mem _ hy)) ⟨x, hx, hp, hq⟩
      have ha := himp a (by simp)
      cases hqa : q a
      · simp; omega
      · simp [ha hqa]; omega

-- how many datatypes have no entry
def Program.missing (P : Program) (T : Array (Option Value)) : Nat :=
  (List.range P.datatypes.length).countP fun d => T[d]?.join.isNone

theorem Program.missing_round {T : Array (Option Value)} (h : P.valueFound T (P.valueRound T) = true) :
    P.missing (P.valueRound T) < P.missing T := by
  refine countP_lt (fun d hd hq => ?_) ?_
  · rw [Program.valueRound_get] at hq
    cases ht : T[d]?.join with
    | none => rfl
    | some v =>
      have hD := List.getElem?_eq_getElem (List.mem_range.mp hd)
      simp [hD, ht] at hq
  · obtain ⟨d, hd, hnew⟩ := List.any_eq_true.mp h
    simp only [Bool.and_eq_true] at hnew
    refine ⟨d, hd, hnew.1, ?_⟩
    cases hr : (P.valueRound T)[d]?.join with
    | none => rw [hr] at hnew; cases hnew.2
    | some _ => rfl

-- a round that finds nothing leaves nothing to find
theorem Program.closed_of_round {T : Array (Option Value)} (h : P.valueFound T (P.valueRound T) = false) :
    ValuesClosed P T := by
  intro d D hD ht
  have hlt : d < P.datatypes.length := by
    rcases Nat.lt_or_ge d P.datatypes.length with h | h
    · exact h
    · rw [List.getElem?_eq_none h] at hD; cases hD
  have := List.any_eq_false.mp h d (List.mem_range.mpr hlt)
  rw [Program.valueRound_get, hD, ht] at this
  simpa using this

-- every round that goes on fills an entry, so as many rounds as there are datatypes are enough
theorem Program.valuesFrom_closed : ∀ (n : Nat) (T : Array (Option Value)), P.missing T < n →
    ValuesClosed P (P.valuesFrom n T)
  | 0, _, h => by omega
  | n + 1, T, h => by
    simp only [Program.valuesFrom]
    split
    · rename_i hf
      have := Program.missing_round hf
      exact Program.valuesFrom_closed n _ (by omega)
    · rename_i hf; exact Program.closed_of_round (by simpa using hf)

theorem Program.values_closed : ValuesClosed P P.values :=
  Program.valuesFrom_closed _ _ (by
    have : P.missing #[] ≤ (List.range P.datatypes.length).length := List.countP_le_length
    rw [List.length_range] at this
    omega)

theorem valueOfCtors_isSome {T : Array (Option Value)} : ∀ {cs : List Constructor} {c j : Nat} {C : Constructor},
    cs[j]? = some C → (C.fields.mapM (Ty.valueIn T)).isSome = true → (valueOfCtors T c cs).isSome = true
  | [], _, _, _, h, _ => by simp at h
  | C :: cs, c, j, C', h, hs => by
    simp only [valueOfCtors]
    split
    · rfl
    · rename_i hn
      cases j with
      | zero => simp at h; subst h; rw [hn] at hs; cases hs
      | succ j => exact valueOfCtors_isSome (by simpa using h) hs

mutual
  theorem Ty.valueIn_complete {T : Array (Option Value)} (hc : ValuesClosed P T) :
      ∀ (v : Value) (τ : Ty), Value.hasTy P v τ = true → (τ.valueIn T).isSome = true
    | _, .bool, _ => rfl
    | _, .int _ _, _ => rfl
    | .data c fs, .data d, h => by
      simp only [Ty.valueIn]
      cases ht : T[d]?.join with
      | some _ => rfl
      | none =>
        simp only [Value.hasTy] at h
        split at h
        · rename_i tys htys
          have hfs := Ty.valuesIn_complete hc fs tys h
          cases hD : P.datatypes[d]? with
          | none => simp [Program.ctorFields?, hD] at htys
          | some D =>
            simp only [Program.ctorFields?, hD, Option.bind_eq_bind, Option.bind_some, Option.map_eq_some_iff] at htys
            obtain ⟨C, hC, rfl⟩ := htys
            have := valueOfCtors_isSome (T := T) (c := 0) hC hfs
            rw [hc d D hD ht] at this
            exact this
        · cases h
    | .bool _, .data _, h => by simp [Value.hasTy] at h
    | .int _, .data _, h => by simp [Value.hasTy] at h

  theorem Ty.valuesIn_complete {T : Array (Option Value)} (hc : ValuesClosed P T) :
      ∀ (vs : List Value) (tys : List Ty), Value.allHaveTy P vs tys = true → (tys.mapM (Ty.valueIn T)).isSome = true
    | [], [], _ => by simp
    | v :: vs, τ :: tys, h => by
      simp only [Value.allHaveTy, Bool.and_eq_true] at h
      have hv := Ty.valueIn_complete hc v τ h.1
      have hvs := Ty.valuesIn_complete hc vs tys h.2
      obtain ⟨w, hw⟩ := Option.isSome_iff_exists.mp hv
      obtain ⟨ws, hws⟩ := Option.isSome_iff_exists.mp hvs
      simp [List.mapM_cons, hw, hws]
    | [], _ :: _, h => by simp [Value.allHaveTy] at h
    | _ :: _, [], h => by simp [Value.allHaveTy] at h
end

-- one is found wherever there is one: a sort refused has no value
theorem Program.sortValue_complete {v : Value} {τ : Ty} (h : Value.hasTy P v τ = true) :
    (P.sortValue τ).isSome = true :=
  Ty.valueIn_complete Program.values_closed v τ h

theorem Program.known_value (h : P.inhabited = true) : ∀ {τ : Ty}, τ.known P = true → ∃ v, Value.hasTy P v τ = true
  | .bool, _ => ⟨.bool false, rfl⟩
  | .int _ _, _ => ⟨.int 0, by simp [Value.hasTy, Nat.two_pow_pos]⟩
  | .data d, hk => by
    simp only [Program.inhabited, Bool.and_eq_true] at h
    have := List.all_eq_true.mp h.1 d (List.mem_range.mpr (by simpa [Ty.known] using hk))
    obtain ⟨v, hv⟩ := Option.isSome_iff_exists.mp this
    exact ⟨v, Program.sortValue_typed hv⟩

-- **there is a reading of the functions with no body**, so what holds of every one says something
theorem Program.inhabited_interp (h : P.inhabited = true) : ∃ I : Interp, I.WellTyped P := by
  refine ⟨⟨fun fn _ => ((P.functions[fn]?.bind fun F => P.sortValue F.result).getD default)⟩, ?_⟩
  intro fn F vs hF hb _
  simp only [Program.inhabited, Bool.and_eq_true] at h
  have := List.all_eq_true.mp h.2 F (List.mem_of_getElem? hF)
  simp only [hb, Option.isSome_none, Bool.false_or] at this
  obtain ⟨v, hv⟩ := Option.isSome_iff_exists.mp this
  simp only [hF, Option.bind_some, Program.sortValue, hv, Option.getD_some]
  exact Program.sortValue_typed hv

end

end EchoKernel
