import EchoKernel.Logic.InstanceInv

/-
evaluation at the carrier and at the instance step together. a term the map takes to its instance
evaluates at related environments to related values, in both directions: at the carrier under `Ie`,
which reads each answer of a carrier through the function standing for it, at the instance under `I`
-/

namespace EchoKernel

variable {P : Program} {M : InstMap}

-- what calling `f` at `vs` answers
def CallEval (P : Program) (I : Interp) (f : Nat) (vs : List Value) (w : Value) : Prop :=
  ∃ F, P.functions[f]? = some F ∧
    ((∃ b, F.body = some b ∧ vs.length = F.params.length ∧ Eval P I (Env.bind (F.params.map (·.1)) vs) [] b w) ∨
      (F.body = none ∧ w = I.opaqueFn f vs))

theorem eval_app_of_call {I : Interp} {ρ : Env} {stk : Stack} {f : Nat} {ty : Ty} {args : List Term}
    {vs : List Value} {w : Value} (ha : EvalList P I ρ stk args vs) (hc : CallEval P I f vs w) :
    Eval P I ρ stk (.app f ty args) w := by
  obtain ⟨F, hF, ⟨b, hb, hl, he⟩ | ⟨hb, rfl⟩⟩ := hc
  · exact .app hF hb ha hl he
  · exact .opaqueApp hF hb ha

theorem CallEval.det {I : Interp} {f : Nat} {vs : List Value} {w w' : Value} (h : CallEval P I f vs w)
    (h' : CallEval P I f vs w') : w = w' := by
  obtain ⟨F, hF, h⟩ := h
  obtain ⟨F', hF', h'⟩ := h'
  rw [hF] at hF'; cases hF'
  rcases h with ⟨b, hb, _, he⟩ | ⟨hb, rfl⟩ <;> rcases h' with ⟨b', hb', _, he'⟩ | ⟨hb', rfl⟩
  · rw [hb] at hb'; cases hb'; exact Eval.det he he'
  · rw [hb] at hb'; cases hb'
  · rw [hb] at hb'; cases hb'
  · rfl

theorem CallEval.typed {I : Interp} (hP : P.wellTyped = true) (hI : I.WellTyped P) {f : Nat} {F : Function}
    {vs : List Value} {w : Value} (hF : P.functions[f]? = some F)
    (hvs : Value.allHaveTy P vs (F.params.map (·.2)) = true) (h : CallEval P I f vs w) :
    Value.hasTy P w F.result = true := by
  obtain ⟨F', hF', ⟨b, hb, _, he⟩ | ⟨hb, rfl⟩⟩ := h <;> rw [hF] at hF' <;> cases hF'
  · exact Eval.typed hP hI he (Env.bind_typed hvs) Stack.typed_nil (Program.body_typed hP hF hb)
  · exact hI _ _ _ hF hb hvs

-- a body's parameters read back from their values, named apart
theorem map_bind_self : ∀ {names : List Nat} {vs : List Value}, names.Nodup → vs.length = names.length →
    names.map (fun i => Env.bind names vs i) = vs := by
  intro names vs hnd hl
  apply List.ext_getElem?
  intro k
  rw [List.getElem?_map]
  rcases Nat.lt_or_ge k names.length with hk | hk
  · rw [List.getElem?_eq_getElem hk]
    simp only [Option.map_some]
    have hv : vs[k]? = some vs[k] := List.getElem?_eq_getElem (by omega)
    rw [hv, bind_at hnd (List.getElem?_eq_getElem hk) hv]
  · rw [List.getElem?_eq_none hk, List.getElem?_eq_none (by omega)]; rfl

theorem evalList_vars {I : Interp} {ρ : Env} :
    ∀ {params : List (Nat × Ty)} {vs : List Value},
      EvalList P I ρ [] (params.map fun (i, ty) => .var i ty) vs → vs = params.map (ρ ·.1)
  | [], _, h => by cases h; rfl
  | (i, ty) :: params, _, h => by
    cases h with
    | cons h₁ h₂ => cases h₁; rw [evalList_vars h₂]; rfl

theorem eval_app_inv {I : Interp} {ρ : Env} {stk : Stack} {f : Nat} {ty : Ty} {args : List Term} {w : Value}
    (h : Eval P I ρ stk (.app f ty args) w) : ∃ vs, EvalList P I ρ stk args vs ∧ CallEval P I f vs w := by
  cases h with
  | app hF hb ha hl hbody => exact ⟨_, ha, _, hF, .inl ⟨_, hb, hl, hbody⟩⟩
  | opaqueApp hF hb ha => exact ⟨_, ha, _, hF, .inr ⟨hb, rfl⟩⟩

theorem evalList_vars_fwd {I : Interp} {ρ : Env} {stk : Stack} :
    ∀ (params : List (Nat × Ty)), EvalList P I ρ stk (params.map fun (i, ty) => Term.var i ty) (params.map (ρ ·.1))
  | [] => .nil
  | (_, _) :: params => .cons .var (evalList_vars_fwd params)

theorem bound_vars {I : Interp} {params : List (Nat × Ty)} (hnd : (params.map (·.1)).Nodup) {vs vs' : List Value}
    (hlen : vs.length = (params.map (·.1)).length)
    (h : EvalList P I (Env.bind (params.map (·.1)) vs) [] (params.map fun (i, ty) => Term.var i ty) vs') :
    vs' = vs := by
  rw [evalList_vars h]
  have := map_bind_self (vs := vs) hnd hlen
  rw [List.map_map] at this
  exact this

-- the frames of two stacks, related at the enclosing arms' field sorts
inductive StkRel (P : Program) (M : InstMap) (C : Ty → Value → Value → Prop) :
    List (List Ty) → Stack → Stack → Prop
  | nil : StkRel P M C [] [] []
  | cons {tys : List Ty} {fs fs' : List Value} {Δ : List (List Ty)} {stk stk' : Stack} :
      IRelL P M C tys fs fs' → StkRel P M C Δ stk stk' → StkRel P M C (tys :: Δ) (fs :: stk) (fs' :: stk')

theorem StkRel.get {C : Ty → Value → Value → Prop} : ∀ {Δ : List (List Ty)} {stk stk' : Stack},
    StkRel P M C Δ stk stk' → ∀ {d : Nat} {tys : List Ty}, Δ[d]? = some tys →
      ∃ fs fs', stk[d]? = some fs ∧ stk'[d]? = some fs' ∧ IRelL P M C tys fs fs'
  | _, _, _, .nil, _, _, h => by simp at h
  | _, _, _, .cons hl hs, d, tys, h => by
    cases d with
    | zero => simp at h; subst h; exact ⟨_, _, rfl, rfl, hl⟩
    | succ d =>
      have := StkRel.get hs (d := d) (by simpa using h)
      simpa using this

-- a body's parameters bound from related arguments are related
theorem bind_rel {C : Ty → Value → Value → Prop} : ∀ {params : List (Nat × Ty)} {xs vs : List Value},
    IRelL P M C (params.map (·.2)) xs vs →
      ∀ i τ, paramCtx params i = some τ →
        IRel P M C τ (Env.bind (params.map (·.1)) xs i) (Env.bind (params.map (·.1)) vs i)
  | [], _, _, _, i, τ, h => by simp [paramCtx] at h
  | (x, τx) :: params, _, _, .cons hx hl, i, τ, h => by
    simp only [paramCtx, List.lookup] at h
    simp only [Env.bind, List.map, List.zip_cons_cons, List.lookup]
    by_cases hix : i = x
    · subst hix; simp at h ⊢; subst h; exact hx
    · have hne : (i == x) = false := by simpa using hix
      simp only [hne] at h ⊢
      exact bind_rel hl i τ h

theorem applyBin_eq_some (ty argTy : Ty) (va vb : Value) :
    applyBin .eq ty argTy va vb = some (.bool (decide (va = vb))) := by
  cases va <;> cases vb <;> simp [applyBin]
  rename_i a b
  by_cases hab : a = b <;> simp [hab]

theorem applyBin_eq {ty argTy : Ty} {va vb v : Value} (h : applyBin .eq ty argTy va vb = some v) :
    v = .bool (decide (va = vb)) := by
  rw [applyBin_eq_some] at h; cases h; rfl

theorem corr_get {known : List Sequent} {g g' : Nat} (h : corrOk P M known g g' = true) :
    ∃ F F', P.functions[g]? = some F ∧ P.functions[g']? = some F' ∧
      F'.params = F.params.map (fun p => (p.1, M.ty p.2)) ∧ F'.result = M.ty F.result ∧
      (∀ b, F.body = some b → (∃ b', F'.body = some b' ∧ b.inst M = some b') ∨ partialOk P M known F F' g g' b = true) ∧
      (F.body = none → g' = g → F.params.all (M.plain ·.2) = true ∧ M.plain F.result = true) := by
  unfold corrOk at h
  split at h
  · rename_i F F' hF hF'
    simp only [Bool.and_eq_true, beq_iff_eq] at h
    obtain ⟨⟨hp, hr⟩, hb⟩ := h
    refine ⟨F, F', hF, hF', hp, hr, fun b hfb => ?_, fun hfb hg => ?_⟩
    · cases hB' : F'.body with
      | none => simp only [hfb, hB'] at hb; exact .inr hb
      | some b' =>
        simp only [hfb, hB'] at hb
        cases hi : b.inst M with
        | none => simp only [hi] at hb; exact .inr hb
        | some b'' => simp only [hi] at hb; exact .inl ⟨b', rfl, by rw [Term.eq_of_beq hb]⟩
    · simp only [hfb, hg, beq_self_eq_true, ite_true, Bool.and_eq_true] at hb; exact hb
  · cases h

-- what an answer read where its domain holds is
theorem partialOk_get {known : List Sequent} {F F' : Function} {g g' : Nat} {b : Term}
    (h : partialOk P M known F F' g g' b = true) :
    g' ≠ g ∧ (F'.params.map (·.1)).Nodup ∧ ∃ D o, M.domains.lookup g = some (D, o) ∧ b = partialBody F D o ∧
      ∀ z ps, M.handedPred F.result = some (z, ps) → ∀ p ∈ ps,
        known.any ((Law.keepsOf F' g' z p (M.handedPremises F.params ++ [Law.definedCall F' g'])).sequent.beq ·) = true := by
  unfold partialOk at h
  simp only [Bool.and_eq_true, bne_iff_ne, ne_eq, decide_eq_true_eq] at h
  obtain ⟨⟨hgg, hnd⟩, h⟩ := h
  split at h
  · rename_i D o hdo
    simp only [Bool.and_eq_true] at h
    obtain ⟨hb, hk⟩ := h
    refine ⟨hgg, hnd, D, o, hdo, Term.eq_of_beq hb, fun z ps hp q hq => ?_⟩
    rw [hp] at hk
    simp only [List.all_eq_true] at hk
    exact hk q hq
  · cases h

-- what a domain's check gives
theorem domainsOk_get (hd : domainsOk P M = true) {g D o : Nat} (h : M.domains.lookup g = some (D, o)) :
    M.fns.lookup D = none ∧ M.fns.lookup o = none ∧ M.partOf D = some (g, true) ∧ M.partOf o = some (g, false) ∧
      ∃ F FD Fo, P.functions[g]? = some F ∧ P.functions[D]? = some FD ∧ P.functions[o]? = some Fo ∧
        FD.body = none ∧ Fo.body = none ∧ FD.result = .bool ∧ Fo.result = F.result ∧
        FD.params.map (·.2) = F.params.map (·.2) ∧ Fo.params.map (·.2) = F.params.map (·.2) ∧
        (P.sortValue F.result).isSome = true := by
  unfold domainsOk at hd
  have := List.all_eq_true.mp hd (g, D, o) (mem_of_lookup' h)
  simp only [Bool.and_eq_true, Option.isNone_iff_eq_none, beq_iff_eq] at this
  obtain ⟨⟨⟨⟨⟨⟨hD, ho⟩, _⟩, _⟩, hpD⟩, hpo⟩, hrest⟩ := this
  refine ⟨hD, ho, hpD, hpo, ?_⟩
  split at hrest
  · rename_i F FD Fo hF hFD hFo
    simp only [Bool.and_eq_true, Option.isNone_iff_eq_none, beq_iff_eq] at hrest
    obtain ⟨⟨⟨⟨⟨⟨hbD, hbo⟩, hrD⟩, hro⟩, hpD'⟩, hpo'⟩, hw⟩ := hrest
    exact ⟨F, FD, Fo, hF, hFD, hFo, hbD, hbo, hrD, hro, hpD', hpo', hw⟩
  · cases hrest

-- an entry of the domains is what its answer looks up, and its answer is mapped
theorem domainsOk_mem (hd : domainsOk P M = true) {g D o : Nat} (hmem : (g, D, o) ∈ M.domains) :
    M.domains.lookup g = some (D, o) ∧ ∃ g', M.fns.lookup g = some g' := by
  unfold domainsOk at hd
  have := List.all_eq_true.mp hd (g, D, o) hmem
  simp only [Bool.and_eq_true, beq_iff_eq, Option.isSome_iff_exists] at this
  obtain ⟨⟨⟨⟨⟨⟨_, _⟩, hg⟩, hl⟩, _⟩, _⟩, _⟩ := this
  exact ⟨hl, hg⟩

theorem partOf_some {n g : Nat} {b : Bool} (h : M.partOf n = some (g, b)) :
    ∃ D o, (g, D, o) ∈ M.domains ∧ (n = D ∨ n = o) := by
  unfold InstMap.partOf at h
  obtain ⟨⟨g₀, D, o⟩, hmem, hf⟩ := List.exists_of_findSome? h
  simp only at hf
  split at hf
  · rename_i hn; cases hf; exact ⟨D, o, hmem, .inl (by simpa using hn)⟩
  · split at hf
    · rename_i hn; cases hf; exact ⟨D, o, hmem, .inr (by simpa using hn)⟩
    · cases hf

-- a function the map names is no domain's predicate or answering function
theorem partOf_mapped (hd : domainsOk P M = true) {n g : Nat} (hn : M.fns.lookup n = some g) : M.partOf n = none := by
  cases hp : M.partOf n with
  | none => rfl
  | some e =>
    obtain ⟨g₀, b⟩ := e
    obtain ⟨D, o, hmem, hno⟩ := partOf_some hp
    unfold domainsOk at hd
    have := List.all_eq_true.mp hd (g₀, D, o) hmem
    simp only [Bool.and_eq_true, Option.isNone_iff_eq_none] at this
    obtain ⟨⟨⟨⟨⟨⟨hD, ho⟩, _⟩, _⟩, _⟩, _⟩, _⟩ := this
    rcases hno with rfl | rfl
    · rw [hD] at hn; cases hn
    · rw [ho] at hn; cases hn

-- an answer read where its domain holds: its predicate true, then its answering function
theorem partial_eval {I : Interp} {F FD Fo : Function} {D o : Nat} (hFD : P.functions[D]? = some FD)
    (hbD : FD.body = none) (hFo : P.functions[o]? = some Fo) (hbo : Fo.body = none)
    (hnd : (F.params.map (·.1)).Nodup) {xs : List Value} (hlen : xs.length = F.params.length) {x : Value}
    (h : Eval P I (Env.bind (F.params.map (·.1)) xs) [] (partialBody F D o) x) :
    I.opaqueFn D xs = .bool true ∧ x = I.opaqueFn o xs := by
  have hlen' : xs.length = (F.params.map (·.1)).length := by simp [hlen]
  unfold partialBody at h
  cases h with
  | iteTrue htest hthen =>
    obtain ⟨vs, hvs, hc⟩ := eval_app_inv htest
    obtain ⟨ws, hws, hc'⟩ := eval_app_inv hthen
    rw [bound_vars hnd hlen' hvs] at hc
    rw [bound_vars hnd hlen' hws] at hc'
    obtain ⟨F₁, hF₁, ⟨b, hb, _⟩ | ⟨_, hv⟩⟩ := hc <;> rw [hFD] at hF₁ <;> cases hF₁
    · rw [hbD] at hb; cases hb
    obtain ⟨F₂, hF₂, ⟨b, hb, _⟩ | ⟨_, hw⟩⟩ := hc' <;> rw [hFo] at hF₂ <;> cases hF₂
    · rw [hbo] at hb; cases hb
    exact ⟨hv.symm, hw⟩
  | iteFalse _ helse => cases helse

theorem partial_eval_back {I : Interp} {F FD Fo : Function} {D o : Nat} (hFD : P.functions[D]? = some FD)
    (hbD : FD.body = none) (hFo : P.functions[o]? = some Fo) (hbo : Fo.body = none)
    (hnd : (F.params.map (·.1)).Nodup) {xs : List Value} (hlen : xs.length = F.params.length)
    (htrue : I.opaqueFn D xs = .bool true) :
    Eval P I (Env.bind (F.params.map (·.1)) xs) [] (partialBody F D o) (I.opaqueFn o xs) := by
  have hlen' : xs.length = (F.params.map (·.1)).length := by simp [hlen]
  have hvars := evalList_vars_fwd (P := P) (I := I) (ρ := Env.bind (F.params.map (·.1)) xs) (stk := []) F.params
  have hself := map_bind_self (vs := xs) hnd hlen'
  rw [List.map_map] at hself
  have he : F.params.map (fun x => Env.bind (F.params.map (·.1)) xs x.1) = xs := hself
  rw [he] at hvars
  unfold partialBody
  refine .iteTrue ?_ (.opaqueApp hFo hbo hvars)
  rw [← htrue]; exact .opaqueApp hFD hbD hvars

theorem params_names {F : Function} {M : InstMap} :
    (F.params.map (fun p => (p.1, M.ty p.2))).map (·.1) = F.params.map (·.1) := by simp

theorem params_tys {F : Function} {M : InstMap} :
    (F.params.map (fun p => (p.1, M.ty p.2))).map (·.2) = (F.params.map (·.2)).map M.ty := by simp

-- what the two evaluations need of the map, the relation and the two readings
structure SimOk (P : Program) (M : InstMap) (known : List Sequent) (I Ie : Interp)
    (C : Ty → Value → Value → Prop) (strict : Bool) (S : List Nat) : Prop where
  hP : P.wellTyped = true
  hI : I.WellTyped P
  hIe : Ie.WellTyped P
  data : dataOk P M = true
  corr : ∀ g g', M.fns.lookup g = some g' → corrOk P M known g g' = true
  -- an intrinsic read alike
  same : ∀ g F, M.fns.lookup g = some g → P.functions[g]? = some F → F.body = none →
    Ie.opaqueFn g = I.opaqueFn g
  -- a carrier's answer and the function standing for it
  call : ∀ g g' F xs vs, M.fns.lookup g = some g' → g' ≠ g → P.functions[g]? = some F → F.body = none →
    IRelL P M C (F.params.map (·.2)) xs vs → Value.allHaveTy P xs (F.params.map (·.2)) = true →
    (∃ w, CallEval P I g' vs w) ∧ ∀ w, CallEval P I g' vs w → IRel P M C F.result (Ie.opaqueFn g xs) w
  typedC : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Value.hasTy P x (.data d) = true →
    Value.hasTy P v τ = true
  bij : strict = false → ∀ τ x v y w, C τ x v → C τ y w → (x = y ↔ v = w)
  closed : strict = true → closedIn P S (Term.eqFree M S) = true
  dom : domainsOk P M = true
  -- an answer read where its domain holds and the function standing for it
  part : ∀ g g' F F' b D o xs vs, M.fns.lookup g = some g' → P.functions[g]? = some F →
    P.functions[g']? = some F' → F'.params = F.params.map (fun p => (p.1, M.ty p.2)) → F'.result = M.ty F.result →
    F.body = some b → partialOk P M known F F' g g' b = true →
    M.domains.lookup g = some (D, o) → IRelL P M C (F.params.map (·.2)) xs vs →
    Value.allHaveTy P xs (F.params.map (·.2)) = true →
    (Ie.opaqueFn D xs = .bool true ↔ ∃ w, CallEval P I g' vs w) ∧
      ∀ w, CallEval P I g' vs w → IRel P M C F.result (Ie.opaqueFn o xs) w

theorem SimOk.bodyFree {known : List Sequent} {I Ie : Interp} {C : Ty → Value → Value → Prop} {strict : Bool}
    {S : List Nat} (hs : SimOk P M known I Ie C strict S) (hq : strict = true) {g : Nat} {F : Function} {b : Term}
    (hg : S.contains g = true) (hF : P.functions[g]? = some F) (hb : F.body = some b) : b.eqFree M S = true := by
  have := hs.closed hq
  simp only [closedIn, List.all_eq_true] at this
  have := this g (by simpa using hg)
  simp only [hF, hb] at this
  exact this

-- related values compare alike, in an assumption because no carrier is compared there
theorem rel_eq {known : List Sequent} {I Ie : Interp} {C : Ty → Value → Value → Prop} {strict : Bool}
    {S : List Nat} (hs : SimOk P M known I Ie C strict S) {a : Ty} {va vb va' vb' : Value}
    (hok : strict = true → M.plain a = true) (ha : IRel P M C a va va') (hb : IRel P M C a vb vb') :
    (va = vb ↔ va' = vb') := by
  cases hq : strict
  · exact rel_bij (hs.bij hq) ha hb
  · have hp := hok hq
    rw [rel_plain hp ha, rel_plain hp hb]

variable {known : List Sequent} {I Ie : Interp} {C : Ty → Value → Value → Prop} {strict : Bool} {S : List Nat}

-- at the carrier, then at the instance
mutual
  theorem sim_fwd (hs : SimOk P M known I Ie C strict S) {ρ : Env} {stk : Stack} {t : Term} {x : Value}
      (he : Eval P Ie ρ stk t x) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {ty : Ty} {t' : Term} {σ : Env} {stk' : Stack},
        typeOf P Γ Δ t = some ty → t.inst M = some t' →
        (∀ i τ, Γ i = some τ → IRel P M C τ (ρ i) (σ i)) → StkRel P M C Δ stk stk' →
        Env.typed P Γ ρ → Stack.typed P stk Δ → (strict = true → t.eqFree M S = true) →
        ∃ v, Eval P I σ stk' t' v ∧ IRel P M C ty x v :=
    match he with
    | .var => fun ht hi hρ _ _ _ _ => by
        obtain ⟨hΓ, rfl⟩ := ty_var ht
        simp only [Term.inst, Option.some.injEq] at hi; subst hi
        exact ⟨_, .var, hρ _ _ hΓ⟩
    | .field hsd hf => fun ht hi _ hstk _ _ _ => by
        obtain ⟨hΔ, rfl⟩ := ty_field ht
        simp only [Term.inst, Option.some.injEq] at hi; subst hi
        obtain ⟨tys, htys, hty⟩ := Option.bind_eq_some_iff.mp hΔ
        obtain ⟨fs, fs', h₁, h₂, hl⟩ := hstk.get htys
        rw [hsd] at h₁; cases h₁
        obtain ⟨x', v, hx, hv, hr⟩ := relL_get hl hty
        rw [hf] at hx; cases hx
        exact ⟨v, .field h₂ hv, hr⟩
    | .int => fun ht hi _ _ _ _ _ => by
        obtain ⟨hp, rfl⟩ := ty_int (M := M) ht
        simp only [Term.inst, Option.some.injEq] at hi; subst hi
        exact ⟨_, .int, .plain hp⟩
    | .bool => fun ht hi _ _ _ _ _ => by
        simp only [typeOf, Option.some.injEq] at ht; subst ht
        simp only [Term.inst, Option.some.injEq] at hi; subst hi
        exact ⟨_, .bool, .plain rfl⟩
    | .ctor (d := d) (c := c) ha => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨tys, hf, hargs, rfl⟩ := ty_ctor ht
        obtain ⟨hc, args', ha', rfl⟩ := inst_ctor hi
        have hq' : strict = true → Term.eqFreeList M S _ = true := fun h => by
          have := hq h; simpa [Term.eqFree] using this
        obtain ⟨vs, hvs, hl⟩ := sim_fwdList hs ha hargs ha' hρ hstk hρt hst hq'
        refine ⟨_, .ctor hvs, ?_⟩
        rcases InstMap.kinds (M := M) (.data d) with hp | ⟨d₁, τ, he₁, hcar⟩ | ⟨d₁, d', he₁, hcar, hso⟩
        · rw [relL_plain (plain_fields hs.data hp hf) hl]; exact .plain hp
        · cases he₁; simp [InstMap.carrier, hcar] at hc
        · cases he₁; exact .mapped hcar hso hf hl
    | .app hF hb ha hlen hbody => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨F, hF', hargs, hres, rfl⟩ := ty_app ht
        rw [hF] at hF'; cases hF'
        obtain ⟨g', args', hg, ha', rfl⟩ := inst_app hi
        have hq' : strict = true → Term.eqFreeList M S _ = true := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this.2
        obtain ⟨xs', hxs, hl⟩ := sim_fwdList hs ha hargs ha' hρ hstk hρt hst hq'
        obtain ⟨F₀, F', hF₀, hF', hpar, hres', hbody', _⟩ := corr_get (hs.corr _ _ hg)
        rw [hF] at hF₀; cases hF₀
        have htyped := EvalList.typed hs.hP hs.hIe ha hρt hst hargs
        rcases hbody' _ hb with ⟨b', hb', hbi⟩ | hpart
        · obtain ⟨v, hv, hr⟩ := sim_fwd hs hbody (Program.body_typed hs.hP hF hb) hbi (bind_rel hl)
            .nil (Env.bind_typed htyped) Stack.typed_nil (fun h => by
              have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this
              exact hs.bodyFree h this.1 hF hb)
          refine ⟨v, .app hF' hb' hxs ?_ ?_, by rw [← hres]; exact hr⟩
          · rw [hpar, List.length_map]; rw [(relL_length hl).2, List.length_map]
          · rw [hpar, params_names]; exact hv
        · -- answered where its domain holds: the predicate held, so the instance's call answers
          obtain ⟨_, hnd', D, o, hdo, hpb, _⟩ := partialOk_get hpart
          obtain ⟨_, _, _, _, _, FD, Fo, _, hFD, hFo, hbD, hbo, _⟩ := domainsOk_get hs.dom hdo
          rw [hpb] at hbody
          obtain ⟨hDt, rfl⟩ := partial_eval hFD hbD hFo hbo (by rw [hpar, params_names] at hnd'; exact hnd') hlen hbody
          obtain ⟨hiff, hrel⟩ := hs.part _ _ _ _ _ _ _ _ _ hg hF hF' hpar hres' hb hpart hdo hl htyped
          obtain ⟨w, hw⟩ := hiff.mp hDt
          exact ⟨w, eval_app_of_call hxs hw, by rw [← hres]; exact hrel w hw⟩
    | .opaqueApp (fn := fn) hF hb ha => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨F, hF', hargs, hres, rfl⟩ := ty_app ht
        rw [hF] at hF'; cases hF'
        obtain ⟨g', args', hg, ha', rfl⟩ := inst_app hi
        have hq' : strict = true → Term.eqFreeList M S _ = true := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this.2
        obtain ⟨vs, hvs, hl⟩ := sim_fwdList hs ha hargs ha' hρ hstk hρt hst hq'
        have htyped := EvalList.typed hs.hP hs.hIe ha hρt hst hargs
        obtain ⟨F₀, F', hF₀, hF', _, _, _, hplain⟩ := corr_get (hs.corr _ _ hg)
        rw [hF] at hF₀; cases hF₀
        by_cases hgg : g' = fn
        · subst hgg
          rw [hF] at hF'; cases hF'
          obtain ⟨hpp, hpr⟩ := hplain hb rfl
          have hxv := relL_plain (by simpa using hpp) hl
          subst hxv
          refine ⟨_, .opaqueApp hF hb hvs, ?_⟩
          rw [hs.same _ _ hg hF hb, ← hres]; exact .plain hpr
        · obtain ⟨⟨w, hw⟩, hrel⟩ := hs.call _ _ _ _ _ hg hgg hF hb hl htyped
          exact ⟨w, eval_app_of_call hvs hw, by rw [← hres]; exact hrel w hw⟩
    | .matchArm (c := c) hsub harm hbody => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨d, D, hsty, hD, harms, rfl⟩ := ty_match ht
        obtain ⟨hnc, s', arms', hsi, hai, rfl⟩ := inst_match hi
        have hnc := hnc d (typeOf_synTy hsty)
        have hqs : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨v, hv, hr⟩ := sim_fwd hs hsub hsty hsi hρ hstk hρt hst (fun h => (hqs h).1)
        have hsv := Eval.typed hs.hP hs.hIe hsub hρt hst hsty
        obtain ⟨Ct, hCt, harm_ty⟩ := armsTyped_get harms harm
        have hcf : P.ctorFields? d c = some Ct.fields := by simp [Program.ctorFields?, hD, hCt]
        simp only [Value.hasTy, hcf] at hsv
        obtain ⟨arm', harm', hai'⟩ := instList_get hai harm
        -- the instance's subject, and its fields related to the carrier's
        obtain ⟨vs, rfl, hl⟩ : ∃ vs, v = .data c vs ∧ IRelL P M C Ct.fields _ vs := by
          rcases InstMap.kinds (M := M) (.data d) with hp | ⟨d₁, τ, he₁, hcar⟩ | ⟨d₁, d', he₁, hcar, hso⟩
          · rw [← rel_plain hp hr]
            exact ⟨_, rfl, relL_refl (plain_fields hs.data hp hcf) (Value.allHaveTy_length hsv)⟩
          · cases he₁; simp [InstMap.carrier, hcar] at hnc
          · cases he₁
            cases hr with
            | plain hp => rw [not_plain_mapped hso] at hp; cases hp
            | carrier hc' _ => rw [hcar] at hc'; cases hc'
            | mapped _ _ hf' hl' => rw [hcf] at hf'; cases hf'; exact ⟨_, rfl, hl'⟩
        obtain ⟨w, hw, hrw⟩ := sim_fwd hs hbody harm_ty hai' hρ (.cons hl hstk) hρt
          (Stack.typed_push hst hsv) (fun h => eqFreeList_get (hqs h).2 harm)
        exact ⟨w, .matchArm hv harm' hw, hrw⟩
    | .iteTrue htest hthen => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨hc, ha, _⟩ := ty_ite ht
        obtain ⟨c', a', b', hci, hai, hbi, rfl⟩ := inst_ite hi
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨vc, hvc, hrc⟩ := sim_fwd hs htest hc hci hρ hstk hρt hst (fun h => (hq' h).1.1)
        rw [← rel_plain rfl hrc] at hvc
        obtain ⟨v, hv, hr⟩ := sim_fwd hs hthen ha hai hρ hstk hρt hst (fun h => (hq' h).1.2)
        exact ⟨v, .iteTrue hvc hv, hr⟩
    | .iteFalse htest helse => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨hc, _, hb⟩ := ty_ite ht
        obtain ⟨c', a', b', hci, hai, hbi, rfl⟩ := inst_ite hi
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨vc, hvc, hrc⟩ := sim_fwd hs htest hc hci hρ hstk hρt hst (fun h => (hq' h).1.1)
        rw [← rel_plain rfl hrc] at hvc
        obtain ⟨v, hv, hr⟩ := sim_fwd hs helse hb hbi hρ hstk hρt hst (fun h => (hq' h).2)
        exact ⟨v, .iteFalse hvc hv, hr⟩
    | .un ha happ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨hx, hok, rfl⟩ := ty_un ht
        obtain ⟨x', hxi, rfl⟩ := inst_un hi
        obtain ⟨hpt, hpa⟩ := unTyOk_plain (M := M) hok
        obtain ⟨va, hva, hra⟩ := sim_fwd hs ha hx hxi hρ hstk hρt hst (fun h => by
          have := hq h; simpa [Term.eqFree] using this)
        rw [← rel_plain hpa hra] at hva
        refine ⟨_, .un hva (by rw [InstMap.ty_plain hpt, InstMap.ty_plain hpa]; exact happ), .plain hpt⟩
    | .bin (op := op) (va := xa) (vb := xb) ha hb happ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨hx, hy, hok, rfl⟩ := ty_bin ht
        obtain ⟨x', y', hxi, hyi, rfl⟩ := inst_bin hi
        obtain ⟨hpt, hpa⟩ := binTyOk_plain (M := M) hok
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨va, hva, hra⟩ := sim_fwd hs ha hx hxi hρ hstk hρt hst (fun h => (hq' h).1.2)
        obtain ⟨vb, hvb, hrb⟩ := sim_fwd hs hb hy hyi hρ hstk hρt hst (fun h => (hq' h).2)
        by_cases hop : op = .eq
        · subst hop
          have hplain : strict = true → M.plain _ = true := fun h => by
            have := (hq' h).1.1; simpa using this
          have hv := applyBin_eq happ
          refine ⟨_, .bin hva hvb (applyBin_eq_some _ _ _ _), ?_⟩
          have hdec : decide (xa = xb) = decide (va = vb) := decide_eq_decide.mpr (rel_eq hs hplain hra hrb)
          rw [hv, hdec]; exact .plain hpt
        · have hp := hpa hop
          rw [← rel_plain hp hra] at hva; rw [← rel_plain hp hrb] at hvb
          refine ⟨_, .bin hva hvb (by rw [InstMap.ty_plain hpt, InstMap.ty_plain hp]; exact happ), .plain hpt⟩

  theorem sim_fwdList (hs : SimOk P M known I Ie C strict S) {ρ : Env} {stk : Stack} {ts : List Term}
      {xs : List Value} (he : EvalList P Ie ρ stk ts xs) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {tys : List Ty} {ts' : List Term} {σ : Env} {stk' : Stack},
        typeOfList P Γ Δ ts = some tys → Term.instList M ts = some ts' →
        (∀ i τ, Γ i = some τ → IRel P M C τ (ρ i) (σ i)) → StkRel P M C Δ stk stk' →
        Env.typed P Γ ρ → Stack.typed P stk Δ → (strict = true → Term.eqFreeList M S ts = true) →
        ∃ vs, EvalList P I σ stk' ts' vs ∧ IRelL P M C tys xs vs :=
    match he with
    | .nil => fun ht hi _ _ _ _ _ => by
        rw [ty_nil ht, instList_nil hi]; exact ⟨[], .nil, .nil⟩
    | .cons h₁ h₂ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨τ, τs, h₁t, h₂t, rfl⟩ := ty_cons ht
        obtain ⟨t', ts', h₁i, h₂i, rfl⟩ := instList_cons hi
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFreeList, Bool.and_eq_true] at this; exact this
        obtain ⟨v, hv, hr⟩ := sim_fwd hs h₁ h₁t h₁i hρ hstk hρt hst (fun h => (hq' h).1)
        obtain ⟨vs, hvs, hl⟩ := sim_fwdList hs h₂ h₂t h₂i hρ hstk hρt hst (fun h => (hq' h).2)
        exact ⟨v :: vs, .cons hv hvs, .cons hr hl⟩
end

-- where the instance's call answers, the predicate holds, so the carrier's call answers too
theorem part_bwd (hs : SimOk P M known I Ie C strict S) {f g' : Nat} {F F' : Function} {b : Term}
    {ρ : Env} {stk : Stack} {args : List Term} {ty : Ty} {xs vs : List Value} {v : Value}
    (hF : P.functions[f]? = some F) (hB : F.body = some b) (hg : M.fns.lookup f = some g')
    (hF' : P.functions[g']? = some F') (hres : F'.result = M.ty F.result)
    (hpart : partialOk P M known F F' f g' b = true) (hpar : F'.params = F.params.map (fun p => (p.1, M.ty p.2)))
    (hxs : EvalList P Ie ρ stk args xs) (hl : IRelL P M C (F.params.map (·.2)) xs vs)
    (htyped : Value.allHaveTy P xs (F.params.map (·.2)) = true) (hc : CallEval P I g' vs v) :
    ∃ x, Eval P Ie ρ stk (.app f ty args) x ∧ IRel P M C F.result x v := by
  obtain ⟨_, hnd', D, o, hdo, hpb, _⟩ := partialOk_get hpart
  obtain ⟨_, _, _, _, _, FD, Fo, _, hFD, hFo, hbD, hbo, _⟩ := domainsOk_get hs.dom hdo
  have hnd : (F.params.map (·.1)).Nodup := by rw [hpar, params_names] at hnd'; exact hnd'
  obtain ⟨hiff, hrel⟩ := hs.part _ _ _ _ _ _ _ _ _ hg hF hF' hpar hres hB hpart hdo hl htyped
  have hlen : xs.length = F.params.length := by rw [(relL_length hl).1, List.length_map]
  have hbody := partial_eval_back hFD hbD hFo hbo hnd hlen (hiff.mpr ⟨v, hc⟩)
  rw [← hpb] at hbody
  exact ⟨_, .app hF hB hxs hlen hbody, hrel v hc⟩

-- at the instance, then at the carrier
mutual
  theorem sim_bwd (hs : SimOk P M known I Ie C strict S) {σ : Env} {stk' : Stack} {t' : Term} {v : Value}
      (he : Eval P I σ stk' t' v) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {ty : Ty} {t : Term} {ρ : Env} {stk : Stack},
        typeOf P Γ Δ t = some ty → t.inst M = some t' →
        (∀ i τ, Γ i = some τ → IRel P M C τ (ρ i) (σ i)) → StkRel P M C Δ stk stk' →
        Env.typed P Γ ρ → Stack.typed P stk Δ → (strict = true → t.eqFree M S = true) →
        ∃ x, Eval P Ie ρ stk t x ∧ IRel P M C ty x v :=
    match he with
    | .var => fun ht hi hρ _ _ _ _ => by
        obtain ⟨ty₀, rfl, _⟩ := inst_to_var hi
        obtain ⟨hΓ, rfl⟩ := ty_var ht
        exact ⟨_, .var, hρ _ _ hΓ⟩
    | .field hsd hf => fun ht hi _ hstk _ _ _ => by
        obtain ⟨ty₀, rfl, _⟩ := inst_to_field hi
        obtain ⟨hΔ, rfl⟩ := ty_field ht
        obtain ⟨tys, htys, hty⟩ := Option.bind_eq_some_iff.mp hΔ
        obtain ⟨fs, fs', h₁, h₂, hl⟩ := hstk.get htys
        rw [hsd] at h₂; cases h₂
        obtain ⟨x, v', hx, hv, hr⟩ := relL_get hl hty
        rw [hf] at hv; cases hv
        exact ⟨x, .field h₁ hx, hr⟩
    | .int => fun ht hi _ _ _ _ _ => by
        have := inst_to_int hi; subst this
        obtain ⟨hp, rfl⟩ := ty_int (M := M) ht
        exact ⟨_, .int, .plain hp⟩
    | .bool => fun ht hi _ _ _ _ _ => by
        have := inst_to_bool hi; subst this
        simp only [typeOf, Option.some.injEq] at ht; subst ht
        exact ⟨_, .bool, .plain rfl⟩
    | .ctor (c := c) ha => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨d, args, rfl, hc, _, hai⟩ := inst_to_ctor hi
        obtain ⟨tys, hf, hargs, rfl⟩ := ty_ctor ht
        have hq' : strict = true → Term.eqFreeList M S _ = true := fun h => by
          have := hq h; simpa [Term.eqFree] using this
        obtain ⟨xs, hxs, hl⟩ := sim_bwdList hs ha hargs hai hρ hstk hρt hst hq'
        refine ⟨_, .ctor hxs, ?_⟩
        rcases InstMap.kinds (M := M) (.data d) with hp | ⟨d₁, τ, he₁, hcar⟩ | ⟨d₁, d', he₁, hcar, hso⟩
        · rw [relL_plain (plain_fields hs.data hp hf) hl]; exact .plain hp
        · cases he₁; simp [InstMap.carrier, hcar] at hc
        · cases he₁; exact .mapped hcar hso hf hl
    | .app (fn := g') hF' hb' ha hlen hbody => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨f, ty₀, args, rfl, hg, _, hai⟩ := inst_to_app hi
        obtain ⟨F, hF, hargs, hres, rfl⟩ := ty_app ht
        have hq' : strict = true → Term.eqFreeList M S args = true := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this.2
        obtain ⟨xs, hxs, hl⟩ := sim_bwdList hs ha hargs hai hρ hstk hρt hst hq'
        obtain ⟨F₀, F', hF₀, hF'', hpar, hres', hbody', _⟩ := corr_get (hs.corr _ _ hg)
        rw [hF] at hF₀; cases hF₀
        rw [hF'] at hF''; cases hF''
        cases hB : F.body with
        | some b =>
          have htyped := EvalList.typed hs.hP hs.hIe hxs hρt hst hargs
          rcases hbody' _ hB with ⟨b', hb'', hbi⟩ | hpart
          · rw [hb'] at hb''; cases hb''
            obtain ⟨x, hx, hr⟩ := sim_bwd hs hbody (Program.body_typed hs.hP hF hB) hbi
              (by rw [hpar, params_names]; exact bind_rel hl) .nil (Env.bind_typed htyped) Stack.typed_nil
              (fun h => by
                have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this
                exact hs.bodyFree h this.1 hF hB)
            refine ⟨x, .app hF hB hxs ?_ hx, by rw [← hres]; exact hr⟩
            rw [(relL_length hl).1, List.length_map]
          · obtain ⟨x, hx, hr⟩ := part_bwd hs hF hB hg hF' hres' hpart hpar hxs hl htyped ⟨_, hF', .inl ⟨_, hb', hlen, hbody⟩⟩
            exact ⟨x, hx, by rw [← hres]; exact hr⟩
        | none =>
          by_cases hgg : g' = f
          · subst hgg; rw [hF] at hF'; cases hF'; rw [hB] at hb'; cases hb'
          · have htyped := EvalList.typed hs.hP hs.hIe hxs hρt hst hargs
            obtain ⟨_, hrel⟩ := hs.call _ _ _ _ _ hg hgg hF hB hl htyped
            exact ⟨_, .opaqueApp hF hB hxs, by rw [← hres]; exact hrel v ⟨_, hF', .inl ⟨_, hb', hlen, hbody⟩⟩⟩
    | .opaqueApp (fn := g') hF' hb' ha => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨f, ty₀, args, rfl, hg, _, hai⟩ := inst_to_app hi
        obtain ⟨F, hF, hargs, hres, rfl⟩ := ty_app ht
        have hq' : strict = true → Term.eqFreeList M S args = true := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this.2
        obtain ⟨xs, hxs, hl⟩ := sim_bwdList hs ha hargs hai hρ hstk hρt hst hq'
        obtain ⟨F₀, F', hF₀, hF'', hpar, hres', hbody', hplain⟩ := corr_get (hs.corr _ _ hg)
        rw [hF] at hF₀; cases hF₀
        rw [hF'] at hF''; cases hF''
        cases hB : F.body with
        | some b =>
          rcases hbody' _ hB with ⟨b', hb'', _⟩ | hpart
          · rw [hb'] at hb''; cases hb''
          · have htyped := EvalList.typed hs.hP hs.hIe hxs hρt hst hargs
            obtain ⟨x, hx, hr⟩ := part_bwd hs hF hB hg hF' hres' hpart hpar hxs hl htyped ⟨_, hF', .inr ⟨hb', rfl⟩⟩
            exact ⟨x, hx, by rw [← hres]; exact hr⟩
        | none =>
          have htyped := EvalList.typed hs.hP hs.hIe hxs hρt hst hargs
          by_cases hgg : g' = f
          · subst hgg
            obtain ⟨hpp, hpr⟩ := hplain hB rfl
            have hxv := relL_plain (by simpa using hpp) hl
            subst hxv
            refine ⟨_, .opaqueApp hF hB hxs, ?_⟩
            rw [hs.same _ _ hg hF hB, ← hres]; exact .plain hpr
          · obtain ⟨_, hrel⟩ := hs.call _ _ _ _ _ hg hgg hF hB hl htyped
            exact ⟨_, .opaqueApp hF hB hxs, by rw [← hres]; exact hrel _ ⟨_, hF', .inr ⟨hb', rfl⟩⟩⟩
    | .matchArm (c := c) (fields := vs) hsub harm' hbody => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨ty₀, s, arms, rfl, hnc, hsi, hai, _⟩ := inst_to_match hi
        obtain ⟨d, D, hsty, hD, harms, rfl⟩ := ty_match ht
        have hnc := hnc d (typeOf_synTy hsty)
        have hqs : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨x, hx, hr⟩ := sim_bwd hs hsub hsty hsi hρ hstk hρt hst (fun h => (hqs h).1)
        have hxv := Eval.typed hs.hP hs.hIe hx hρt hst hsty
        obtain ⟨arm, harm, hai'⟩ := instList_get_rev hai harm'
        obtain ⟨Ct, hCt, harm_ty⟩ := armsTyped_get harms harm
        have hcf : P.ctorFields? d c = some Ct.fields := by simp [Program.ctorFields?, hD, hCt]
        obtain ⟨xs, rfl, hl⟩ : ∃ xs, x = .data c xs ∧ IRelL P M C Ct.fields xs vs := by
          rcases InstMap.kinds (M := M) (.data d) with hp | ⟨d₁, τ, he₁, hcar⟩ | ⟨d₁, d', he₁, hcar, hso⟩
          · rw [rel_plain hp hr] at hxv ⊢
            simp only [Value.hasTy, hcf] at hxv
            exact ⟨_, rfl, relL_refl (plain_fields hs.data hp hcf) (Value.allHaveTy_length hxv)⟩
          · cases he₁; simp [InstMap.carrier, hcar] at hnc
          · cases he₁
            cases hr with
            | plain hp => rw [not_plain_mapped hso] at hp; cases hp
            | carrier hc' _ => rw [hcar] at hc'; cases hc'
            | mapped _ _ hf' hl' => rw [hcf] at hf'; cases hf'; exact ⟨_, rfl, hl'⟩
        simp only [Value.hasTy, hcf] at hxv
        obtain ⟨w, hw, hrw⟩ := sim_bwd hs hbody harm_ty hai' hρ (.cons hl hstk) hρt
          (Stack.typed_push hst hxv) (fun h => eqFreeList_get (hqs h).2 harm)
        exact ⟨w, .matchArm hx harm hw, hrw⟩
    | .iteTrue htest hthen => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨c, a, b, rfl, hci, hai, hbi⟩ := inst_to_ite hi
        obtain ⟨hc, ha, _⟩ := ty_ite ht
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨xc, hxc, hrc⟩ := sim_bwd hs htest hc hci hρ hstk hρt hst (fun h => (hq' h).1.1)
        rw [rel_plain rfl hrc] at hxc
        obtain ⟨x, hx, hr⟩ := sim_bwd hs hthen ha hai hρ hstk hρt hst (fun h => (hq' h).1.2)
        exact ⟨x, .iteTrue hxc hx, hr⟩
    | .iteFalse htest helse => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨c, a, b, rfl, hci, hai, hbi⟩ := inst_to_ite hi
        obtain ⟨hc, _, hb⟩ := ty_ite ht
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨xc, hxc, hrc⟩ := sim_bwd hs htest hc hci hρ hstk hρt hst (fun h => (hq' h).1.1)
        rw [rel_plain rfl hrc] at hxc
        obtain ⟨x, hx, hr⟩ := sim_bwd hs helse hb hbi hρ hstk hρt hst (fun h => (hq' h).2)
        exact ⟨x, .iteFalse hxc hx, hr⟩
    | .un ha happ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨ty₀, a₀, x, rfl, rfl, rfl, hxi⟩ := inst_to_un hi
        obtain ⟨hx, hok, rfl⟩ := ty_un ht
        obtain ⟨hpt, hpa⟩ := unTyOk_plain (M := M) hok
        obtain ⟨xa, hxa, hra⟩ := sim_bwd hs ha hx hxi hρ hstk hρt hst (fun h => by
          have := hq h; simpa [Term.eqFree] using this)
        rw [rel_plain hpa hra] at hxa
        rw [InstMap.ty_plain hpt, InstMap.ty_plain hpa] at happ
        exact ⟨_, .un hxa happ, .plain hpt⟩
    | .bin (op := op) (va := ya) (vb := yb) ha hb happ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨ty₀, a₀, x, y, rfl, rfl, rfl, hxi, hyi⟩ := inst_to_bin hi
        obtain ⟨hx, hy, hok, rfl⟩ := ty_bin ht
        obtain ⟨hpt, hpa⟩ := binTyOk_plain (M := M) hok
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFree, Bool.and_eq_true] at this; exact this
        obtain ⟨xa, hxa, hra⟩ := sim_bwd hs ha hx hxi hρ hstk hρt hst (fun h => (hq' h).1.2)
        obtain ⟨xb, hxb, hrb⟩ := sim_bwd hs hb hy hyi hρ hstk hρt hst (fun h => (hq' h).2)
        by_cases hop : op = .eq
        · subst hop
          have hplain : strict = true → M.plain _ = true := fun h => by
            have := (hq' h).1.1; simpa using this
          have hv := applyBin_eq happ
          refine ⟨_, .bin hxa hxb (applyBin_eq_some _ _ _ _), ?_⟩
          have hdec : decide (xa = xb) = decide (ya = yb) := decide_eq_decide.mpr (rel_eq hs hplain hra hrb)
          rw [hv, hdec]; exact .plain hpt
        · have hp := hpa hop
          rw [rel_plain hp hra] at hxa; rw [rel_plain hp hrb] at hxb
          rw [InstMap.ty_plain hpt, InstMap.ty_plain hp] at happ
          exact ⟨_, .bin hxa hxb happ, .plain hpt⟩

  theorem sim_bwdList (hs : SimOk P M known I Ie C strict S) {σ : Env} {stk' : Stack} {ts' : List Term}
      {vs : List Value} (he : EvalList P I σ stk' ts' vs) :
      ∀ {Γ : Ctx} {Δ : List (List Ty)} {tys : List Ty} {ts : List Term} {ρ : Env} {stk : Stack},
        typeOfList P Γ Δ ts = some tys → Term.instList M ts = some ts' →
        (∀ i τ, Γ i = some τ → IRel P M C τ (ρ i) (σ i)) → StkRel P M C Δ stk stk' →
        Env.typed P Γ ρ → Stack.typed P stk Δ → (strict = true → Term.eqFreeList M S ts = true) →
        ∃ xs, EvalList P Ie ρ stk ts xs ∧ IRelL P M C tys xs vs :=
    match he with
    | .nil => fun ht hi _ _ _ _ _ => by
        have := instList_to_nil hi; subst this
        rw [ty_nil ht]; exact ⟨[], .nil, .nil⟩
    | .cons h₁ h₂ => fun ht hi hρ hstk hρt hst hq => by
        obtain ⟨t, ts₀, rfl, h₁i, h₂i⟩ := instList_to_cons hi
        obtain ⟨τ, τs, h₁t, h₂t, rfl⟩ := ty_cons ht
        have hq' : strict = true → _ := fun h => by
          have := hq h; simp only [Term.eqFreeList, Bool.and_eq_true] at this; exact this
        obtain ⟨x, hx, hr⟩ := sim_bwd hs h₁ h₁t h₁i hρ hstk hρt hst (fun h => (hq' h).1)
        obtain ⟨xs, hxs, hl⟩ := sim_bwdList hs h₂ h₂t h₂i hρ hstk hρt hst (fun h => (hq' h).2)
        exact ⟨x :: xs, .cons hx hxs, .cons hr hl⟩
end

end EchoKernel
