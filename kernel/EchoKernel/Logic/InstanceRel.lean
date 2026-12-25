import EchoKernel.Logic.InstanceValues

/-
what the datatype check gives, and how `enc`, `dec` and `IRel` agree with the sorts: a value at
the instance read at the carrier has the carrier's sort, read back it is itself, and a related pair
has the sorts of the two sides
-/

namespace EchoKernel

variable {P : Program} {M : InstMap} {Hd : Ty → Value → Prop}

theorem mem_of_lookup' {β : Type} : ∀ {l : List (Nat × β)} {q : Nat} {b : β}, l.lookup q = some b → (q, b) ∈ l
  | [], _, _, h => by simp at h
  | (x, c) :: l, q, b, h => by
    simp only [List.lookup] at h
    by_cases hq : q = x
    · subst hq; simp at h; subst h; simp
    · have : (q == x) = false := by simpa using hq
      simp only [this] at h
      exact List.mem_cons_of_mem _ (mem_of_lookup' h)

theorem zip_all_get {α β : Type} {p : α × β → Bool} :
    ∀ {l : List α} {l' : List β}, (l.zip l').all p = true → l'.length = l.length →
      ∀ {i : Nat} {a : α}, l[i]? = some a → ∃ b, l'[i]? = some b ∧ p (a, b) = true
  | [], _, _, _, _, _, ha => by simp at ha
  | _ :: _, [], _, hl, _, _, _ => by simp at hl
  | x :: l, y :: l', h, hl, i, a, ha => by
    simp only [List.zip_cons_cons, List.all_cons, Bool.and_eq_true] at h
    cases i with
    | zero => simp at ha; subst ha; exact ⟨y, rfl, h.1⟩
    | succ i => simp at ha hl; simpa using zip_all_get h.2 hl ha

theorem InstMap.ty_plain {ty : Ty} (h : M.plain ty = true) : M.ty ty = ty := by
  cases ty with
  | data d =>
    simp only [InstMap.plain, Bool.and_eq_true, Option.isNone_iff_eq_none] at h
    simp [InstMap.ty, h.1, h.2]
  | _ => rfl

theorem InstMap.ty_carrier {d : Nat} {τ : Ty} (h : M.carriers.lookup d = some τ) : M.ty (.data d) = τ := by
  simp [InstMap.ty, h]

theorem InstMap.ty_mapped {d d' : Nat} (h : M.carriers.lookup d = none) (h' : M.sorts.lookup d = some d') :
    M.ty (.data d) = .data d' := by
  simp [InstMap.ty, h, h']

-- the three kinds of sort
theorem InstMap.kinds (ty : Ty) :
    M.plain ty = true ∨ (∃ d τ, ty = .data d ∧ M.carriers.lookup d = some τ) ∨
      (∃ d d', ty = .data d ∧ M.carriers.lookup d = none ∧ M.sorts.lookup d = some d') := by
  cases ty with
  | data d =>
    cases hc : M.carriers.lookup d with
    | some τ => exact .inr (.inl ⟨d, τ, rfl, hc⟩)
    | none =>
      cases hs : M.sorts.lookup d with
      | some d' => exact .inr (.inr ⟨d, d', rfl, hc, hs⟩)
      | none => exact .inl (by simp [InstMap.plain, hc, hs])
  | _ => exact .inl rfl

theorem not_plain_carrier {d : Nat} {τ : Ty} (h : M.carriers.lookup d = some τ) : M.plain (.data d) = false := by
  simp [InstMap.plain, h]

theorem not_plain_mapped {d d' : Nat} (h : M.sorts.lookup d = some d') : M.plain (.data d) = false := by
  simp [InstMap.plain, h]

section data
variable (hd : dataOk P M = true)
include hd

theorem dataOk_carrier {d : Nat} {τ : Ty} (h : M.carriers.lookup d = some τ) :
    ∃ D, P.datatypes[d]? = some D ∧ carrierShape d D = true ∧ (P.sortValue τ).isSome = true := by
  simp only [dataOk, Bool.and_eq_true, List.all_eq_true] at hd
  have := hd.1.1 (d, τ) (mem_of_lookup h)
  simp only at this
  split at this
  · rename_i D τ' hD hτ
    rw [h] at hτ; cases hτ
    simp only [Bool.and_eq_true] at this
    exact ⟨D, hD, this.1, this.2⟩
  · cases this

theorem dataOk_mapped {d d' : Nat} (h : M.carriers.lookup d = none) (h' : M.sorts.lookup d = some d') :
    ∃ D D', P.datatypes[d]? = some D ∧ P.datatypes[d']? = some D' ∧ D'.ctors.length = D.ctors.length ∧
      ∀ (c : Nat) (C : Constructor), D.ctors[c]? = some C → ∃ C' : Constructor, D'.ctors[c]? = some C' ∧ C'.fields = C.fields.map M.ty := by
  simp only [dataOk, Bool.and_eq_true, List.all_eq_true] at hd
  have := hd.1.2 (d, d') (mem_of_lookup' h')
  simp only [InstMap.carrier, h, Option.isSome_none, Bool.false_or, h', Option.getD_some] at this
  split at this
  · rename_i D D' hD hD'
    simp only [Bool.and_eq_true, beq_iff_eq] at this
    refine ⟨D, D', hD, hD', this.1, fun c C hC => ?_⟩
    obtain ⟨C', hC', hf⟩ := zip_all_get this.2 this.1 hC
    simp only [beq_iff_eq] at hf
    exact ⟨C', hC', hf⟩
  · cases this

theorem dataOk_plain {d : Nat} {D : Datatype} {c : Nat} {C : Constructor} (hp : M.plain (.data d) = true)
    (hD : P.datatypes[d]? = some D) (hC : D.ctors[c]? = some C) : C.fields.all M.plain = true := by
  simp only [dataOk, Bool.and_eq_true, List.all_eq_true] at hd
  have hlt : d < P.datatypes.length := by
    rcases Nat.lt_or_ge d P.datatypes.length with h | h
    · exact h
    · rw [List.getElem?_eq_none h] at hD; cases hD
  have := hd.2 d (List.mem_range.mpr hlt)
  simp only [hp, Bool.not_true, Bool.false_or, hD, List.all_eq_true] at this
  exact List.all_eq_true.mpr (this C (List.mem_of_getElem? hC))

theorem mapped_fields {d d' c : Nat} {tys : List Ty} (h : M.carriers.lookup d = none)
    (h' : M.sorts.lookup d = some d') (hf : P.ctorFields? d c = some tys) :
    P.ctorFields? d' c = some (tys.map M.ty) := by
  obtain ⟨D, D', hD, hD', _, hC⟩ := dataOk_mapped hd h h'
  simp only [Program.ctorFields?, hD, Option.bind_eq_bind, Option.bind_some, Option.map_eq_some_iff] at hf
  obtain ⟨C, hCc, rfl⟩ := hf
  obtain ⟨C', hC', hfl⟩ := hC c C hCc
  simp [Program.ctorFields?, hD', hC', hfl]

theorem mapped_fields_rev {d d' c : Nat} {tys' : List Ty} (h : M.carriers.lookup d = none)
    (h' : M.sorts.lookup d = some d') (hf : P.ctorFields? d' c = some tys') :
    ∃ tys, P.ctorFields? d c = some tys ∧ tys' = tys.map M.ty := by
  obtain ⟨D, D', hD, hD', hl, hC⟩ := dataOk_mapped hd h h'
  simp only [Program.ctorFields?, hD', Option.bind_eq_bind, Option.bind_some, Option.map_eq_some_iff] at hf
  obtain ⟨C', hC'c, rfl⟩ := hf
  have hlt : c < D.ctors.length := by
    rw [← hl]
    rcases Nat.lt_or_ge c D'.ctors.length with h | h
    · exact h
    · rw [List.getElem?_eq_none h] at hC'c; cases hC'c
  obtain ⟨C, hCc⟩ : ∃ C, D.ctors[c]? = some C := ⟨_, List.getElem?_eq_getElem hlt⟩
  obtain ⟨C'', hC'', hfl⟩ := hC c C hCc
  rw [hC'c] at hC''; cases hC''
  exact ⟨C.fields, by simp [Program.ctorFields?, hD, hCc], hfl⟩

theorem plain_fields {d c : Nat} {tys : List Ty} (hp : M.plain (.data d) = true)
    (hf : P.ctorFields? d c = some tys) : tys.all M.plain = true := by
  simp only [Program.ctorFields?, Option.bind_eq_bind, Option.map_eq_some_iff] at hf
  obtain ⟨C, hC, rfl⟩ := hf
  cases hD : P.datatypes[d]? with
  | none => simp [hD] at hC
  | some D => simp [hD] at hC; exact dataOk_plain hd hp hD hC

end data

theorem hasTy_data' {v : Value} {d : Nat} (h : Value.hasTy P v (.data d) = true) :
    ∃ c vs tys, v = .data c vs ∧ P.ctorFields? d c = some tys ∧ Value.allHaveTy P vs tys = true := by
  cases v with
  | data c vs =>
    simp only [Value.hasTy] at h
    split at h
    · rename_i tys htys; exact ⟨c, vs, tys, rfl, htys, h⟩
    · cases h
  | _ => simp [Value.hasTy] at h

theorem allHaveTy_cons {v : Value} {vs : List Value} {t : Ty} {ts : List Ty} :
    Value.allHaveTy P (v :: vs) (t :: ts) = true ↔ Value.hasTy P v t = true ∧ Value.allHaveTy P vs ts = true := by
  simp [Value.allHaveTy]

-- the equations of `enc` and `dec`, by the kind of sort
theorem enc_plain {v : Value} {ty : Ty} (h : M.plain ty = true) : enc P M v ty = v := by
  cases ty with
  | data d =>
    simp only [InstMap.plain, Bool.and_eq_true, Option.isNone_iff_eq_none] at h
    cases v <;> simp [enc, h.1, h.2]
  | _ => cases v <;> simp [enc]

theorem enc_carrier {v : Value} {d : Nat} {τ : Ty} (h : M.carriers.lookup d = some τ) :
    enc P M v (.data d) = eCode v := by
  cases v <;> simp [enc, h]

theorem enc_mapped {c d d' : Nat} {vs : List Value} (h : M.carriers.lookup d = none)
    (h' : M.sorts.lookup d = some d') :
    enc P M (.data c vs) (.data d) = .data c (encL P M vs (fieldsOf P d c)) := by
  simp [enc, h, h']

theorem dec_plain {x : Value} {ty : Ty} (h : M.plain ty = true) : dec P M Hd x ty = x := by
  cases ty with
  | data d =>
    simp only [InstMap.plain, Bool.and_eq_true, Option.isNone_iff_eq_none] at h
    cases x <;> simp [dec, h.1, h.2]
  | _ => cases x <;> simp [dec]

theorem dec_carrier {x : Value} {d : Nat} {τ : Ty} (h : M.carriers.lookup d = some τ) :
    dec P M Hd x (.data d) = rOf P Hd τ x := by
  cases x <;> simp [dec, h]

theorem dec_mapped {c d d' : Nat} {xs : List Value} (h : M.carriers.lookup d = none)
    (h' : M.sorts.lookup d = some d') :
    dec P M Hd (.data c xs) (.data d) = .data c (decL P M Hd xs (fieldsOf P d c)) := by
  simp [dec, h, h']

theorem fieldsOf_some {d c : Nat} {tys : List Ty} (h : P.ctorFields? d c = some tys) : fieldsOf P d c = tys := by
  simp [fieldsOf, h]

section data
variable (hd : dataOk P M = true)
include hd

mutual
  theorem enc_typed : ∀ (v : Value) (ty : Ty), Value.hasTy P v (M.ty ty) = true →
      Value.hasTy P (enc P M v ty) ty = true
    | .data c vs, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; rwa [InstMap.ty_plain hp] at h
      · obtain ⟨D, hD, hsh, _⟩ := dataOk_carrier hd hc
        rw [enc_carrier hc]; exact carrierNat_typed hD hsh _
      · rw [InstMap.ty_mapped hc hs] at h
        obtain ⟨c', vs', tys', he, hf', hall⟩ := hasTy_data' h
        cases he
        obtain ⟨tys, hf, rfl⟩ := mapped_fields_rev hd hc hs hf'
        rw [enc_mapped hc hs, fieldsOf_some hf]
        simp only [Value.hasTy, hf]
        exact encL_typed vs tys hall
    | .bool b, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; rwa [InstMap.ty_plain hp] at h
      · obtain ⟨D, hD, hsh, _⟩ := dataOk_carrier hd hc
        rw [enc_carrier hc]; exact carrierNat_typed hD hsh _
      · rw [InstMap.ty_mapped hc hs] at h; simp [Value.hasTy] at h
    | .int n, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; rwa [InstMap.ty_plain hp] at h
      · obtain ⟨D, hD, hsh, _⟩ := dataOk_carrier hd hc
        rw [enc_carrier hc]; exact carrierNat_typed hD hsh _
      · rw [InstMap.ty_mapped hc hs] at h; simp [Value.hasTy] at h

  theorem encL_typed : ∀ (vs : List Value) (tys : List Ty), Value.allHaveTy P vs (tys.map M.ty) = true →
      Value.allHaveTy P (encL P M vs tys) tys = true
    | [], [], _ => rfl
    | v :: vs, t :: ts, h => by
      simp only [List.map_cons, allHaveTy_cons] at h
      simp only [encL, allHaveTy_cons]
      exact ⟨enc_typed v t h.1, encL_typed vs ts h.2⟩
    | [], _ :: _, h => by simp [Value.allHaveTy] at h
    | _ :: _, [], h => by simp [Value.allHaveTy] at h
end

mutual
  theorem dec_typed : ∀ (x : Value) (ty : Ty), Value.hasTy P x ty = true →
      Value.hasTy P (dec P M Hd x ty) (M.ty ty) = true
    | .data c xs, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp, InstMap.ty_plain hp]; exact h
      · obtain ⟨_, _, _, hw⟩ := dataOk_carrier hd hc
        rw [dec_carrier hc, InstMap.ty_carrier hc]; exact rOf_typed hw _
      · obtain ⟨c', xs', tys, he, hf, hall⟩ := hasTy_data' h
        cases he
        rw [dec_mapped hc hs, InstMap.ty_mapped hc hs, fieldsOf_some hf]
        simp only [Value.hasTy, mapped_fields hd hc hs hf]
        exact decL_typed xs tys hall
    | .bool b, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp, InstMap.ty_plain hp]; exact h
      · obtain ⟨_, _, _, hw⟩ := dataOk_carrier hd hc
        rw [dec_carrier hc, InstMap.ty_carrier hc]; exact rOf_typed hw _
      · simp [Value.hasTy] at h
    | .int n, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp, InstMap.ty_plain hp]; exact h
      · obtain ⟨_, _, _, hw⟩ := dataOk_carrier hd hc
        rw [dec_carrier hc, InstMap.ty_carrier hc]; exact rOf_typed hw _
      · simp [Value.hasTy] at h

  theorem decL_typed : ∀ (xs : List Value) (tys : List Ty), Value.allHaveTy P xs tys = true →
      Value.allHaveTy P (decL P M Hd xs tys) (tys.map M.ty) = true
    | [], [], _ => rfl
    | x :: xs, t :: ts, h => by
      simp only [allHaveTy_cons] at h
      simp only [decL, List.map_cons, allHaveTy_cons]
      exact ⟨dec_typed x t h.1, decL_typed xs ts h.2⟩
    | [], _ :: _, h => by simp [Value.allHaveTy] at h
    | _ :: _, [], h => by simp [Value.allHaveTy] at h
end


end data

section rel
variable {C : Ty → Value → Value → Prop}

theorem rel_plain {ty : Ty} {x v : Value} (hp : M.plain ty = true) (h : IRel P M C ty x v) : x = v := by
  cases h with
  | plain _ => rfl
  | carrier hc _ => rw [not_plain_carrier hc] at hp; cases hp
  | mapped _ hs _ _ => rw [not_plain_mapped hs] at hp; cases hp

theorem relL_plain : ∀ {tys : List Ty} {xs vs : List Value}, tys.all M.plain = true →
    IRelL P M C tys xs vs → xs = vs
  | _, _, _, _, .nil => rfl
  | _ :: _, _, _, hp, .cons h hl => by
    simp only [List.all_cons, Bool.and_eq_true] at hp
    rw [rel_plain hp.1 h, relL_plain hp.2 hl]

theorem relL_refl : ∀ {tys : List Ty} {xs : List Value}, tys.all M.plain = true →
    xs.length = tys.length → IRelL P M C tys xs xs
  | [], [], _, _ => .nil
  | t :: ts, x :: xs, hp, hl => by
    simp only [List.all_cons, Bool.and_eq_true] at hp
    exact .cons (.plain hp.1) (relL_refl hp.2 (by simpa using hl))
  | [], _ :: _, _, hl => by simp at hl
  | _ :: _, [], _, hl => by simp at hl

theorem relL_length : ∀ {tys : List Ty} {xs vs : List Value}, IRelL P M C tys xs vs →
    xs.length = tys.length ∧ vs.length = tys.length
  | _, _, _, .nil => ⟨rfl, rfl⟩
  | _, _, _, .cons _ hl => by simp [relL_length hl]

theorem relL_get : ∀ {tys : List Ty} {xs vs : List Value}, IRelL P M C tys xs vs →
    ∀ {i : Nat} {ty : Ty}, tys[i]? = some ty → ∃ x v, xs[i]? = some x ∧ vs[i]? = some v ∧ IRel P M C ty x v
  | _, _, _, .nil, _, _, h => by simp at h
  | _, _, _, .cons hx hl, i, ty, h => by
    cases i with
    | zero => simp at h; subst h; exact ⟨_, _, rfl, rfl, hx⟩
    | succ i =>
      have := relL_get hl (i := i) (by simpa using h)
      simpa using this

-- a related pair has the instance's sort where the carrier's value has the carrier's
mutual
  theorem rel_typed (hd : dataOk P M = true)
      (hC : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Value.hasTy P x (.data d) = true →
        Value.hasTy P v τ = true) :
      ∀ {ty : Ty} {x v : Value}, IRel P M C ty x v → Value.hasTy P x ty = true → Value.hasTy P v (M.ty ty) = true
    | _, _, _, .plain hp, h => by rw [InstMap.ty_plain hp]; exact h
    | _, _, _, .carrier hc hcv, h => by rw [InstMap.ty_carrier hc]; exact hC _ _ _ _ hc hcv h
    | _, _, _, .mapped hc hs hf hl, h => by
      rw [InstMap.ty_mapped hc hs]
      simp only [Value.hasTy, hf] at h
      simp only [Value.hasTy, mapped_fields hd hc hs hf]
      exact relL_typed hd hC hl h

  theorem relL_typed (hd : dataOk P M = true)
      (hC : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Value.hasTy P x (.data d) = true →
        Value.hasTy P v τ = true) :
      ∀ {tys : List Ty} {xs vs : List Value}, IRelL P M C tys xs vs → Value.allHaveTy P xs tys = true →
        Value.allHaveTy P vs (tys.map M.ty) = true
    | _, _, _, .nil, _ => rfl
    | _, _, _, .cons hx hl, h => by
      simp only [allHaveTy_cons, List.map_cons] at h ⊢
      exact ⟨rel_typed hd hC hx h.1, relL_typed hd hC hl h.2⟩
end

-- a related pair read back: the instance's value
mutual
  theorem rel_dec (hC : ∀ τ x v, C τ x v → rOf P Hd τ x = v) :
      ∀ {ty : Ty} {x v : Value}, IRel P M C ty x v → dec P M Hd x ty = v
    | _, _, _, .plain hp => dec_plain hp
    | _, _, _, .carrier hc hcv => by rw [dec_carrier hc]; exact hC _ _ _ hcv
    | _, _, _, .mapped hc hs hf hl => by
      rw [dec_mapped hc hs, fieldsOf_some hf, relL_dec hC hl]

  theorem relL_dec (hC : ∀ τ x v, C τ x v → rOf P Hd τ x = v) :
      ∀ {tys : List Ty} {xs vs : List Value}, IRelL P M C tys xs vs → decL P M Hd xs tys = vs
    | _, _, _, .nil => rfl
    | _, _, _, .cons hx hl => by simp only [decL]; rw [rel_dec hC hx, relL_dec hC hl]
end

-- a value whose sort is a handed carrier's is handed
def HandedAt (M : InstMap) (Hd : Ty → Value → Prop) (ty : Ty) (v : Value) : Prop :=
  ∀ h, M.handedPred ty = some h → Hd (M.ty ty) v

-- what no datatype over carriers holds: a handed carrier
def HandedFree (P : Program) (M : InstMap) : Prop :=
  ∀ d d' c tys, M.carriers.lookup d = none → M.sorts.lookup d = some d' → P.ctorFields? d c = some tys →
    ∀ ty ∈ tys, M.handedPred ty = none

theorem handedAt_none {ty : Ty} {v : Value} (h : M.handedPred ty = none) : HandedAt M Hd ty v := by
  intro h' hh; rw [h] at hh; cases hh

-- a value of the instance, handed where its sort says, and what it reads as at the carrier are related
mutual
  theorem enc_rel (hd : dataOk P M = true) (hfree : HandedFree P M)
      (hC : ∀ d τ w, M.carriers.lookup d = some τ → Value.hasTy P w τ = true → HandedAt M Hd (.data d) w →
        C τ (eCode w) w) :
      ∀ (v : Value) (ty : Ty), Value.hasTy P v (M.ty ty) = true → HandedAt M Hd ty v → IRel P M C ty (enc P M v ty) v
    | .data c vs, ty, h, hh => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; exact .plain hp
      · rw [enc_carrier hc]; rw [InstMap.ty_carrier hc] at h; exact .carrier hc (hC _ _ _ hc h hh)
      · rw [InstMap.ty_mapped hc hs] at h
        obtain ⟨c', vs', tys', he, hf', hall⟩ := hasTy_data' h
        cases he
        obtain ⟨tys, hf, rfl⟩ := mapped_fields_rev hd hc hs hf'
        rw [enc_mapped hc hs, fieldsOf_some hf]
        exact .mapped hc hs hf (encL_rel hd hfree hC vs tys hall (hfree _ _ _ _ hc hs hf))
    | .bool b, ty, h, hh => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; exact .plain hp
      · rw [enc_carrier hc]; rw [InstMap.ty_carrier hc] at h; exact .carrier hc (hC _ _ _ hc h hh)
      · rw [InstMap.ty_mapped hc hs] at h; simp [Value.hasTy] at h
    | .int n, ty, h, hh => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [enc_plain hp]; exact .plain hp
      · rw [enc_carrier hc]; rw [InstMap.ty_carrier hc] at h; exact .carrier hc (hC _ _ _ hc h hh)
      · rw [InstMap.ty_mapped hc hs] at h; simp [Value.hasTy] at h

  theorem encL_rel (hd : dataOk P M = true) (hfree : HandedFree P M)
      (hC : ∀ d τ w, M.carriers.lookup d = some τ → Value.hasTy P w τ = true → HandedAt M Hd (.data d) w →
        C τ (eCode w) w) :
      ∀ (vs : List Value) (tys : List Ty), Value.allHaveTy P vs (tys.map M.ty) = true →
        (∀ ty ∈ tys, M.handedPred ty = none) → IRelL P M C tys (encL P M vs tys) vs
    | [], [], _, _ => .nil
    | v :: vs, t :: ts, h, hn => by
      simp only [List.map_cons, allHaveTy_cons] at h
      exact .cons (enc_rel hd hfree hC v t h.1 (handedAt_none (hn t (by simp))))
        (encL_rel hd hfree hC vs ts h.2 (fun ty hty => hn ty (List.mem_cons_of_mem _ hty)))
    | [], _ :: _, h, _ => by simp [Value.allHaveTy] at h
    | _ :: _, [], h, _ => by simp [Value.allHaveTy] at h
end

-- a relation that is one to one at each carrier is one to one at every sort
mutual
  theorem rel_bij (hC : ∀ τ x v y w, C τ x v → C τ y w → (x = y ↔ v = w)) :
      ∀ {ty : Ty} {x v y w : Value}, IRel P M C ty x v → IRel P M C ty y w → (x = y ↔ v = w)
    | _, _, _, _, _, .plain hp, h₂ => by rw [rel_plain hp h₂]
    | _, _, _, _, _, .carrier hc hcv, h₂ => by
      cases h₂ with
      | plain hp => rw [not_plain_carrier hc] at hp; cases hp
      | carrier hc' hcv' => rw [hc] at hc'; cases hc'; exact hC _ _ _ _ _ hcv hcv'
      | mapped hc' _ _ _ => rw [hc] at hc'; cases hc'
    | _, _, _, _, _, @IRel.mapped _ _ _ _ _ c _ _ _ hc hs hf hl, h₂ => by
      cases h₂ with
      | plain hp => rw [not_plain_mapped hs] at hp; cases hp
      | carrier hc' _ => rw [hc] at hc'; cases hc'
      | @mapped _ _ c' _ _ _ _ _ hf' hl' =>
        by_cases hcc : c = c'
        · subst hcc; rw [hf] at hf'; cases hf'
          simp only [Value.data.injEq, true_and]
          exact relL_bij hC hl hl'
        · simp [hcc]

  theorem relL_bij (hC : ∀ τ x v y w, C τ x v → C τ y w → (x = y ↔ v = w)) :
      ∀ {tys : List Ty} {xs vs ys ws : List Value}, IRelL P M C tys xs vs → IRelL P M C tys ys ws →
        (xs = ys ↔ vs = ws)
    | _, _, _, _, _, .nil, h₂ => by cases h₂; simp
    | _, _, _, _, _, .cons hx hl, h₂ => by
      cases h₂ with
      | cons hy hl' =>
        simp only [List.cons.injEq]
        rw [rel_bij hC hx hy, relL_bij hC hl hl']
end

end rel

-- the retraction's relation: the instance's value is what the carrier's reads back as
def CR (P : Program) (Hd : Ty → Value → Prop) : Ty → Value → Value → Prop := fun τ x v => v = rOf P Hd τ x

mutual
  theorem dec_rel (hd : dataOk P M = true) :
      ∀ (x : Value) (ty : Ty), Value.hasTy P x ty = true → IRel P M (CR P Hd) ty x (dec P M Hd x ty)
    | .data c xs, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp]; exact .plain hp
      · rw [dec_carrier hc]; exact .carrier hc rfl
      · obtain ⟨c', xs', tys, he, hf, hall⟩ := hasTy_data' h
        cases he
        rw [dec_mapped hc hs, fieldsOf_some hf]
        exact .mapped hc hs hf (decL_rel hd xs tys hall)
    | .bool b, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp]; exact .plain hp
      · rw [dec_carrier hc]; exact .carrier hc rfl
      · simp [Value.hasTy] at h
    | .int n, ty, h => by
      rcases InstMap.kinds (M := M) ty with hp | ⟨d, τ, rfl, hc⟩ | ⟨d, d', rfl, hc, hs⟩
      · rw [dec_plain hp]; exact .plain hp
      · rw [dec_carrier hc]; exact .carrier hc rfl
      · simp [Value.hasTy] at h

  theorem decL_rel (hd : dataOk P M = true) :
      ∀ (xs : List Value) (tys : List Ty), Value.allHaveTy P xs tys = true →
        IRelL P M (CR P Hd) tys xs (decL P M Hd xs tys)
    | [], [], _ => .nil
    | x :: xs, t :: ts, h => by
      simp only [allHaveTy_cons] at h
      exact .cons (dec_rel hd x t h.1) (decL_rel hd xs ts h.2)
    | [], _ :: _, h => by simp [Value.allHaveTy] at h
    | _ :: _, [], h => by simp [Value.allHaveTy] at h
end

-- the encoding's relation: the carrier's value is the instance's written as a natural
def CE (P : Program) (Hd : Ty → Value → Prop) : Ty → Value → Value → Prop :=
  fun τ x v => x = eCode v ∧ Value.hasTy P v τ = true ∧ Hd τ v

end EchoKernel
