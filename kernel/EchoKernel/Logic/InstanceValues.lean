import EchoKernel.Logic.InstanceDefs

/-
values at the instance read at the carrier and back. a carrier's values are the naturals, so each
value of the instance's sort is written as one through an injective code; read back, a carrier value
nothing wrote is the sort's witness. `IRel C` relates a value at the carrier to one at the instance,
sort by sort, with `C` saying what it is at a carrier itself
-/

namespace EchoKernel

-- a natural as a prefix-free word
def unary : Nat → List Bool
  | 0 => [false]
  | n + 1 => true :: unary n

theorem unary_app : ∀ {n m : Nat} {s t : List Bool}, unary n ++ s = unary m ++ t → n = m ∧ s = t
  | 0, 0, _, _, h => by simp [unary] at h; exact ⟨rfl, h⟩
  | 0, _ + 1, _, _, h => by simp [unary] at h
  | _ + 1, 0, _, _, h => by simp [unary] at h
  | _ + 1, _ + 1, _, _, h => by
    simp only [unary, List.cons_append, List.cons.injEq, true_and] at h
    obtain ⟨h1, h2⟩ := unary_app h
    exact ⟨by omega, h2⟩

mutual
  def Value.code : Value → List Bool
    | .bool b => [false, false, b]
    | .int n => false :: true :: unary n
    | .data c fs => true :: (unary c ++ Value.codeList fs)

  def Value.codeList : List Value → List Bool
    | [] => [false]
    | v :: vs => true :: (Value.code v ++ Value.codeList vs)
end

mutual
  theorem Value.code_app : ∀ {v w : Value} {s t : List Bool}, v.code ++ s = w.code ++ t → v = w ∧ s = t
    | .bool b, .bool b', _, _, h => by
      simp only [Value.code, List.cons_append, List.nil_append, List.cons.injEq, true_and] at h
      exact ⟨by rw [h.1], h.2⟩
    | .int n, .int m, _, _, h => by
      simp only [Value.code, List.cons_append, List.cons.injEq, true_and] at h
      obtain ⟨h1, h2⟩ := unary_app h
      exact ⟨by rw [h1], h2⟩
    | .data c fs, .data c' fs', s, t, h => by
      simp only [Value.code, List.cons_append, List.cons.injEq, true_and, List.append_assoc] at h
      obtain ⟨h1, h2⟩ := unary_app h
      obtain ⟨h3, h4⟩ := Value.codeList_app h2
      exact ⟨by rw [h1, h3], h4⟩
    | .bool _, .int _, _, _, h | .int _, .bool _, _, _, h => by simp [Value.code] at h
    | .bool _, .data _ _, _, _, h | .data _ _, .bool _, _, _, h => by simp [Value.code] at h
    | .int _, .data _ _, _, _, h | .data _ _, .int _, _, _, h => by simp [Value.code] at h

  theorem Value.codeList_app : ∀ {vs ws : List Value} {s t : List Bool},
      Value.codeList vs ++ s = Value.codeList ws ++ t → vs = ws ∧ s = t
    | [], [], _, _, h => by simp [Value.codeList] at h; exact ⟨rfl, h⟩
    | [], _ :: _, _, _, h | _ :: _, [], _, _, h => by simp [Value.codeList] at h
    | v :: vs, w :: ws, _, _, h => by
      simp only [Value.codeList, List.cons_append, List.cons.injEq, true_and, List.append_assoc] at h
      obtain ⟨h1, h2⟩ := Value.code_app h
      obtain ⟨h3, h4⟩ := Value.codeList_app h2
      exact ⟨by rw [h1, h3], h4⟩
end

theorem Value.code_inj {v w : Value} (h : v.code = w.code) : v = w :=
  (Value.code_app (s := []) (t := []) (by rw [h])).1

def bitsNat : List Bool → Nat
  | [] => 0
  | b :: bs => 2 * bitsNat bs + (if b then 2 else 1)

theorem bitsNat_inj : ∀ {a b : List Bool}, bitsNat a = bitsNat b → a = b
  | [], [], _ => rfl
  | [], b :: _, h => by cases b <;> simp [bitsNat] at h <;> omega
  | a :: _, [], h => by cases a <;> simp [bitsNat] at h <;> omega
  | a :: as, b :: bs, h => by
    have : bitsNat as = bitsNat bs ∧ a = b := by
      cases a <;> cases b <;> simp [bitsNat] at h <;> first | exact ⟨by omega, rfl⟩ | omega
    rw [bitsNat_inj this.1, this.2]

-- the carrier's `n`th value
def carrierNat : Nat → Value
  | 0 => .data 0 []
  | n + 1 => .data 1 [carrierNat n]

theorem carrierNat_inj : ∀ {n m : Nat}, carrierNat n = carrierNat m → n = m
  | 0, 0, _ => rfl
  | 0, _ + 1, h | _ + 1, 0, h => by simp [carrierNat] at h
  | _ + 1, _ + 1, h => by simp [carrierNat] at h; rw [carrierNat_inj h]

def eCode (v : Value) : Value := carrierNat (bitsNat v.code)

theorem eCode_inj {v w : Value} (h : eCode v = eCode w) : v = w :=
  Value.code_inj (bitsNat_inj (carrierNat_inj h))

theorem carrierNat_typed {P : Program} {d : Nat} {D : Datatype} (hD : P.datatypes[d]? = some D)
    (hs : carrierShape d D = true) : ∀ n, Value.hasTy P (carrierNat n) (.data d) = true := by
  unfold carrierShape at hs
  split at hs
  · rename_i C₀ C₁ hc
    simp only [Bool.and_eq_true, List.isEmpty_iff, beq_iff_eq] at hs
    intro n
    induction n with
    | zero =>
      simp [carrierNat, Value.hasTy, Program.ctorFields?, hD, hc, hs.1, Value.allHaveTy]
    | succ n ih =>
      simp [carrierNat, Value.hasTy, Program.ctorFields?, hD, hc, hs.2, Value.allHaveTy]
      simpa [Value.hasTy] using ih
  · cases hs

theorem List.exists_of_findSome? {α β : Type} {f : α → Option β} :
    ∀ {l : List α} {b : β}, l.findSome? f = some b → ∃ a ∈ l, f a = some b
  | [], _, h => by simp at h
  | a :: l, b, h => by
    simp only [List.findSome?] at h
    split at h
    · rename_i b' hb; cases h; exact ⟨a, by simp, hb⟩
    · obtain ⟨a', ha', hf⟩ := List.exists_of_findSome? h
      exact ⟨a', List.mem_cons_of_mem _ ha', hf⟩

-- what a reading answers where the instance has nothing to say
def wit (P : Program) (τ : Ty) : Value := (P.sortValue τ).getD default

theorem wit_typed {P : Program} {τ : Ty} (h : (P.sortValue τ).isSome = true) :
    Value.hasTy P (wit P τ) τ = true := by
  cases hw : P.sortValue τ with
  | none => simp [hw] at h
  | some v => simp only [wit, hw, Option.getD_some]; exact Program.sortValue_typed hw

-- a carrier value read back at the instance sort, as a value handed as `Hd` says: the one it codes,
-- else some handed value, else the one found of the sort
noncomputable def rOf (P : Program) (Hd : Ty → Value → Prop) (τ : Ty) (x : Value) : Value :=
  open Classical in
  if h : ∃ v, Value.hasTy P v τ = true ∧ Hd τ v ∧ eCode v = x then Classical.choose h
  else if h' : ∃ v, Value.hasTy P v τ = true ∧ Hd τ v then Classical.choose h' else wit P τ

theorem rOf_eCode {P : Program} {Hd : Ty → Value → Prop} {τ : Ty} {v : Value} (hv : Value.hasTy P v τ = true)
    (hh : Hd τ v) : rOf P Hd τ (eCode v) = v := by
  have h : ∃ w, Value.hasTy P w τ = true ∧ Hd τ w ∧ eCode w = eCode v := ⟨v, hv, hh, rfl⟩
  simp only [rOf, h, dite_true]
  exact eCode_inj (Classical.choose_spec h).2.2

theorem rOf_typed {P : Program} {Hd : Ty → Value → Prop} {τ : Ty} (hw : (P.sortValue τ).isSome = true)
    (x : Value) : Value.hasTy P (rOf P Hd τ x) τ = true := by
  unfold rOf
  split
  · rename_i h; exact (Classical.choose_spec h).1
  · split
    · rename_i h; exact (Classical.choose_spec h).1
    · exact wit_typed hw

theorem rOf_handed {P : Program} {Hd : Ty → Value → Prop} {τ : Ty} (hex : ∃ v, Value.hasTy P v τ = true ∧ Hd τ v)
    (x : Value) : Hd τ (rOf P Hd τ x) := by
  unfold rOf
  split
  · rename_i h; exact (Classical.choose_spec h).2.1
  · exact (Classical.choose_spec hex).2

def fieldsOf (P : Program) (d c : Nat) : List Ty := (P.ctorFields? d c).getD []

section
variable (P : Program) (M : InstMap) (Hd : Ty → Value → Prop)

-- a value of the instance sort, read at the carrier's
mutual
  def enc : Value → Ty → Value
    | .data c vs, .data d =>
      match M.carriers.lookup d with
      | some _ => eCode (.data c vs)
      | none =>
        match M.sorts.lookup d with
        | some _ => .data c (encL vs (fieldsOf P d c))
        | none => .data c vs
    | v, .data d =>
      match M.carriers.lookup d with
      | some _ => eCode v
      | none => v
    | v, _ => v

  def encL : List Value → List Ty → List Value
    | v :: vs, t :: ts => enc v t :: encL vs ts
    | _, _ => []
end

-- a value at the carrier's sort, read at the instance
mutual
  noncomputable def dec : Value → Ty → Value
    | .data c xs, .data d =>
      match M.carriers.lookup d with
      | some τ => rOf P Hd τ (.data c xs)
      | none =>
        match M.sorts.lookup d with
        | some _ => .data c (decL xs (fieldsOf P d c))
        | none => .data c xs
    | x, .data d =>
      match M.carriers.lookup d with
      | some τ => rOf P Hd τ x
      | none => x
    | x, _ => x

  noncomputable def decL : List Value → List Ty → List Value
    | x :: xs, t :: ts => dec x t :: decL xs ts
    | _, _ => []
end

mutual
  inductive IRel (C : Ty → Value → Value → Prop) : Ty → Value → Value → Prop
    | plain {ty : Ty} {x : Value} : M.plain ty = true → IRel C ty x x
    | carrier {d : Nat} {τ : Ty} {x v : Value} : M.carriers.lookup d = some τ → C τ x v → IRel C (.data d) x v
    | mapped {d d' c : Nat} {tys : List Ty} {xs vs : List Value} : M.carriers.lookup d = none →
        M.sorts.lookup d = some d' → P.ctorFields? d c = some tys → IRelL C tys xs vs →
        IRel C (.data d) (.data c xs) (.data c vs)

  inductive IRelL (C : Ty → Value → Value → Prop) : List Ty → List Value → List Value → Prop
    | nil : IRelL C [] [] []
    | cons {ty : Ty} {tys : List Ty} {x v : Value} {xs vs : List Value} :
        IRel C ty x v → IRelL C tys xs vs → IRelL C (ty :: tys) (x :: xs) (v :: vs)
end

end

end EchoKernel
