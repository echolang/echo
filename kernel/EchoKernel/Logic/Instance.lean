import EchoKernel.Logic.InstanceSim

/-
a generic law, proven at its carriers under its assumptions, holds at an instance the check accepts.
the reading of the carrier world that makes it so: each answer of a carrier is the function standing
for it at the instance, at its arguments read back, its answer written as a carrier value; every other
intrinsic as it is. the law holds there, because its assumptions do: each is its instance's, proven,
read through the retraction, which compares no carrier. its premises at the instance are its premises
at the encoded environment, and its claim there is the instance's claim

a value of an instance sort may be one the type's laws are not about (a string past half the address
space): the instance and each assumption there take each carrier's value handed as the sort's predicate
says, the retraction reads a carrier value back as a handed value, and an answer handed arguments hands
a handed answer back
-/

namespace EchoKernel

variable {P : Program} {M : InstMap}

-- a value of an instance sort, handed as its premises say under `I`
def Handed (P : Program) (I : Interp) (M : InstMap) (τ : Ty) (v : Value) : Prop :=
  ∀ z ps t, M.handed.lookup τ = some (z, ps, t) → ∀ p ∈ ps, Truth P I (Env.bind [z] [v]) p

-- the reading of the carrier world an instance under `I` stands for; a domain is where the instance's call answers
noncomputable def instInterp (P : Program) (M : InstMap) (I : Interp) : Interp where
  opaqueFn g xs :=
    open Classical in
    if M.answer P g then
      match M.fns.lookup g, P.functions[g]? with
      | some g', some F =>
        if h : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w then
          enc P M (Classical.choose h) F.result
        else default
      | _, _ => default
    else
      match M.partOf g with
      | some (g₀, isDomain) =>
        match M.fns.lookup g₀, P.functions[g₀]? with
        | some g', some F =>
          if isDomain then .bool (decide (∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w))
          else if h : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w then
            enc P M (Classical.choose h) F.result
          else wit P F.result
        | _, _ => default
      | none => I.opaqueFn g xs

theorem instInterp_outside {I : Interp} {g : Nat} (h : M.answer P g = false) (hp : M.partOf g = none) :
    (instInterp P M I).opaqueFn g = I.opaqueFn g := by
  funext xs; simp [instInterp, h, hp]

theorem instInterp_domain {I : Interp} {D g g' : Nat} {F : Function} (ha : M.answer P D = false)
    (hp : M.partOf D = some (g, true)) (hg : M.fns.lookup g = some g') (hF : P.functions[g]? = some F)
    (xs : List Value) :
    ((instInterp P M I).opaqueFn D xs = .bool true ↔
      ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w) ∧
    ∃ b, (instInterp P M I).opaqueFn D xs = .bool b := by
  simp only [instInterp, ha, hp, hg, hF, Bool.false_eq_true, ite_false, ite_true]
  exact ⟨by simp, _, rfl⟩

theorem instInterp_answering {I : Interp} {o g g' : Nat} {F : Function} (ha : M.answer P o = false)
    (hp : M.partOf o = some (g, false)) (hg : M.fns.lookup g = some g') (hF : P.functions[g]? = some F)
    (xs : List Value) :
    (∀ h : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w,
      (instInterp P M I).opaqueFn o xs = enc P M (Classical.choose h) F.result) ∧
    ((¬ ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w) →
      (instInterp P M I).opaqueFn o xs = wit P F.result) := by
  refine ⟨fun h => ?_, fun h => ?_⟩
  · simp only [instInterp, ha, hp, hg, hF, Bool.false_eq_true, ite_false, h, dite_true]
  · simp only [instInterp, ha, hp, hg, hF, Bool.false_eq_true, ite_false, h, dite_false]

theorem instInterp_answer {I : Interp} {g g' : Nat} {F : Function} (hg : M.fns.lookup g = some g') (hgg : g' ≠ g)
    (hF : P.functions[g]? = some F) (hb : F.body = none) (xs : List Value)
    (h : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w) :
    (instInterp P M I).opaqueFn g xs = enc P M (Classical.choose h) F.result := by
  have ha : M.answer P g = true := by simp [InstMap.answer, hg, hF, hb, hgg]
  simp only [instInterp, ha, ite_true, hg, hF, h, dite_true]

theorem mapM_mem_rev {α β : Type} {f : α → Option β} :
    ∀ {l : List α} {l' : List β}, l.mapM f = some l' → ∀ b ∈ l', ∃ a ∈ l, f a = some b
  | [], l', h, b, hb => by simp at h; subst h; simp at hb
  | a :: l, l', h, b, hb => by
    simp only [List.mapM_cons, Option.pure_def, Option.bind_eq_bind, Option.bind_eq_some_iff,
      Option.some.injEq] at h
    obtain ⟨b₀, hb₀, bs, hbs, rfl⟩ := h
    rcases List.mem_cons.mp hb with rfl | hb
    · exact ⟨a, by simp, hb₀⟩
    · obtain ⟨a', ha', hf⟩ := mapM_mem_rev hbs b hb
      exact ⟨a', List.mem_cons_of_mem _ ha', hf⟩

theorem mapM_mem {α β : Type} {f : α → Option β} :
    ∀ {l : List α} {l' : List β}, l.mapM f = some l' → ∀ a ∈ l, ∃ b ∈ l', f a = some b
  | [], _, _, a, ha => by simp at ha
  | a :: l, l', h, a₀, ha => by
    simp only [List.mapM_cons, Option.pure_def, Option.bind_eq_bind, Option.bind_eq_some_iff,
      Option.some.injEq] at h
    obtain ⟨b₀, hb₀, bs, hbs, rfl⟩ := h
    rcases List.mem_cons.mp ha with rfl | ha
    · exact ⟨b₀, by simp, hb₀⟩
    · obtain ⟨b', hb', hf⟩ := mapM_mem hbs a₀ ha
      exact ⟨b', List.mem_cons_of_mem _ hb', hf⟩

theorem Sequent.eq_of_beq {s t : Sequent} (h : s.beq t = true) : s = t := by
  simp only [Sequent.beq, Bool.and_eq_true, beq_iff_eq] at h
  obtain ⟨⟨hv, hh⟩, hg⟩ := h
  cases s; cases t
  simp only at hv hh hg
  rw [hv, Atom.eq_of_beqList hh, Atom.eq_of_beq hg]

theorem known_of_any {known : List Sequent} {s : Sequent} (h : known.any (s.beq ·) = true) : s ∈ known := by
  obtain ⟨t, ht, hb⟩ := List.any_eq_true.mp h
  rw [Sequent.eq_of_beq hb]; exact ht

theorem wellSorted_bind {params : List (Nat × Ty)} {vs : List Value} (hnd : (params.map (·.1)).Nodup)
    (hvs : Value.allHaveTy P vs (params.map (·.2)) = true) :
    Env.wellSorted P (Env.bind (params.map (·.1)) vs) params := by
  intro p hp
  obtain ⟨k, hk, rfl⟩ := List.getElem_of_mem hp
  have hlen := Value.allHaveTy_length hvs
  simp only [List.length_map] at hlen
  have hv : vs[k]? = some vs[k] := List.getElem?_eq_getElem (by omega)
  rw [bind_at hnd (by simp [hk]) hv]
  exact Value.allHaveTy_get hvs hv (by simp [hk])

-- a premise over `z` read at a term holds where it holds of the term's value
theorem truth_subst {I : Interp} {ρ : Env} {z : Nat} {p s : Term} {w : Value} (hp : p.varsIn (· == z) = true)
    (hs : ∀ stk, Eval P I ρ stk s w) : Truth P I ρ (p.subst (single z s)) ↔ Truth P I (Env.bind [z] [w]) p := by
  let ρ' : Env := fun j => if j = z then w else ρ j
  have h1 : Truth P I ρ (p.subst (single z s)) ↔ Truth P I ρ' p := by
    unfold Truth
    refine Eval.subst_iff (fun j s' hj stk => ?_) (fun j hj => ?_)
    · simp only [single] at hj
      split at hj
      · rename_i hjz; cases hj; simp only [ρ', hjz, ite_true]; exact hs stk
      · cases hj
    · simp only [single] at hj
      split at hj
      · cases hj
      · rename_i hjz; simp [ρ', hjz]
  rw [h1]
  have hag : ∀ i, (i == z) = true → ρ' i = Env.bind [z] [w] i := fun i hi => by
    simp only [beq_iff_eq] at hi; subst hi; simp [ρ', Env.bind]
  exact ⟨Eval.frame hag hp, Eval.frame (fun i hi => (hag i hi).symm) hp⟩

theorem lookup_mem_eq {α β : Type} [DecidableEq α] :
    ∀ {l : List (α × β)} {a : α} {b : β}, l.lookup a = some b → (a, b) ∈ l
  | [], _, _, h => by simp at h
  | (x, c) :: l, a, b, h => by
    simp only [List.lookup] at h
    by_cases hx : a = x
    · subst hx; simp at h; subst h; simp
    · have : (a == x) = false := by simpa using hx
      simp only [this] at h
      exact List.mem_cons_of_mem _ (lookup_mem_eq h)

theorem handedPred_some {ty : Ty} {z : Nat} {ps : List Term} (hh : M.handedPred ty = some (z, ps)) :
    ∃ d τ t, ty = .data d ∧ M.carriers.lookup d = some τ ∧ M.handed.lookup τ = some (z, ps, t) := by
  unfold InstMap.handedPred at hh
  split at hh
  · rename_i d
    split at hh
    · rename_i τ hc
      obtain ⟨⟨z', ps', t⟩, hl, he⟩ := Option.map_eq_some_iff.mp hh
      simp only [Prod.mk.injEq] at he; obtain ⟨rfl, rfl⟩ := he
      exact ⟨d, τ, t, rfl, hc, hl⟩
    · cases hh
  · cases hh

theorem mem_handedAt {i : Nat} {ty : Ty} {p : Term} (hp : p ∈ M.handedAt i ty) :
    ∃ z ps q, M.handedPred ty = some (z, ps) ∧ q ∈ ps ∧ p = q.subst (single z (.var i (M.ty ty))) := by
  unfold InstMap.handedAt at hp
  split at hp
  · rename_i z ps hh
    obtain ⟨q, hq, rfl⟩ := List.mem_map.mp hp
    exact ⟨z, ps, q, hh, hq, rfl⟩
  · simp at hp

-- at a carrier's sort, handed as the premises there say is handed as the instance sort is
theorem handed_of_at {I : Interp} {d : Nat} {τ : Ty} {w : Value} (hc : M.carriers.lookup d = some τ)
    (hh : HandedAt M (Handed P I M) (.data d) w) : Handed P I M τ w := by
  intro z ps t hl
  have hp : M.handedPred (.data d) = some (z, ps) := by simp [InstMap.handedPred, hc, hl]
  have := hh _ hp
  rw [InstMap.ty_carrier hc] at this
  exact this z ps t hl

theorem handedOk_free {known : List Sequent} (hh : handedOk P M known = true) : HandedFree P M := by
  intro d d' c tys hc hs hf ty hty
  simp only [handedOk, Bool.and_eq_true, List.all_eq_true] at hh
  have := hh.2 (d, d') (mem_of_lookup' hs)
  simp only [InstMap.carrier, hc, Option.isSome_none, Bool.false_or] at this
  cases hD : P.datatypes[d]? with
  | none => simp [Program.ctorFields?, hD] at hf
  | some D =>
    simp only [Program.ctorFields?, hD, Option.bind_eq_bind, Option.bind_some, Option.map_eq_some_iff] at hf
    obtain ⟨C, hC, rfl⟩ := hf
    simp only [hD, List.all_eq_true] at this
    simpa using this C (List.mem_of_getElem? hC) ty hty

-- what the check says of each handed sort
theorem handedOk_sort {known : List Sequent} (hh : handedOk P M known = true) {τ : Ty} {z : Nat} {ps : List Term}
    {t : Term} (hl : M.handed.lookup τ = some (z, ps, t)) :
    (∀ p ∈ ps, p.varsIn (· == z) = true) ∧ t.scoped 0 = true ∧ typeOf P (paramCtx []) [] t = some τ ∧
      (definedLaw τ t).sequent ∈ known ∧ ∀ p ∈ ps, (witnessLaw z p t).sequent ∈ known := by
  simp only [handedOk, Bool.and_eq_true, List.all_eq_true] at hh
  have := hh.1 (τ, z, ps, t) (lookup_mem_eq hl)
  simp only [Bool.and_eq_true, List.all_eq_true, beq_iff_eq] at this
  obtain ⟨⟨⟨⟨hv, hs⟩, hty⟩, hd⟩, hw⟩ := this
  exact ⟨hv, hs, hty, known_of_any hd, fun p hp => known_of_any (hw p hp)⟩

theorem handedOk_vars {known : List Sequent} (hh : handedOk P M known = true) {ty : Ty} {z : Nat} {ps : List Term}
    (hp : M.handedPred ty = some (z, ps)) : ∀ p ∈ ps, p.varsIn (· == z) = true := by
  obtain ⟨_, _, _, _, _, hl⟩ := handedPred_some hp
  exact (handedOk_sort hh hl).1

-- each carrier's instance sort has a handed value: its witness, or the term the premises are shown of
theorem handed_exists {known : List Sequent} {I : Interp} (hP : P.wellTyped = true) (hI : I.WellTyped P)
    (hd : dataOk P M = true) (hh : handedOk P M known = true) (hknown : ∀ L ∈ known, L.Valid P I)
    {d : Nat} {τ : Ty} (hc : M.carriers.lookup d = some τ) :
    ∃ v, Value.hasTy P v τ = true ∧ Handed P I M τ v := by
  cases hl : M.handed.lookup τ with
  | none =>
    obtain ⟨_, _, _, hw⟩ := dataOk_carrier hd hc
    exact ⟨wit P τ, wit_typed hw, fun z ps t h' => by rw [hl] at h'; cases h'⟩
  | some e =>
    obtain ⟨z, ps, t⟩ := e
    obtain ⟨hvars, hsc, hty, hdef, hwit⟩ := handedOk_sort hh hl
    let ρ : Env := fun _ => default
    have hρ : Env.wellSorted P ρ [] := by intro p hp; cases hp
    have ht := Law.holds_of_valid (hknown _ hdef) ρ hρ (by intro p hp; simp [definedLaw] at hp)
    simp only [definedLaw] at ht
    obtain ⟨v, hv⟩ : ∃ v, Eval P I ρ [] t v := by
      cases ht with
      | bin ha _ _ => exact ⟨_, ha⟩
    refine ⟨v, Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty, fun z' ps' t' hl' => ?_⟩
    rw [hl] at hl'; cases hl'
    intro p hp
    have hw := Law.holds_of_valid (hknown _ (hwit p hp)) ρ hρ (by intro q hq; simp [witnessLaw] at hq)
    simp only [witnessLaw] at hw
    exact (truth_subst (hvars p hp) (fun stk => Eval.closed hsc hv)).mp hw

-- the handed premises of parameters hold where their arguments are related, handed as `C` says
theorem handed_premises {known : List Sequent} {I : Interp} {C : Ty → Value → Value → Prop}
    (hh : handedOk P M known = true)
    (hC5 : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Handed P I M τ v)
    {params : List (Nat × Ty)} (hnd : (params.map (·.1)).Nodup) {xs vs : List Value}
    (hl : IRelL P M C (params.map (·.2)) xs vs) :
    ∀ p ∈ M.handedPremises params, Truth P I (Env.bind (params.map (·.1)) vs) p := by
  intro p hp
  simp only [InstMap.handedPremises, List.mem_flatMap] at hp
  obtain ⟨⟨i, ty⟩, hmem, hp⟩ := hp
  obtain ⟨z, ps, q, hpred, hq, rfl⟩ := mem_handedAt hp
  have hvars := handedOk_vars hh hpred q hq
  obtain ⟨d, τ, t, rfl, hc, hl'⟩ := handedPred_some hpred
  have hi := lookup_of_mem_nodup hnd hmem
  have hr := bind_rel hl i (.data d) (by simpa [paramCtx] using hi)
  refine (truth_subst hvars (fun stk => .var)).mpr ?_
  generalize Env.bind (params.map (·.1)) xs i = x at hr
  generalize Env.bind (params.map (·.1)) vs i = v at hr ⊢
  cases hr with
  | plain hp' => rw [not_plain_carrier hc] at hp'; cases hp'
  | carrier hc' hcv => rw [hc] at hc'; cases hc'; exact hC5 _ _ _ _ hc hcv z ps t hl' q hq
  | mapped hc' _ _ _ => rw [hc] at hc'; cases hc'

-- a function shown total at handed arguments answers at every handed argument of its sorts
theorem total_call {I : Interp} {g : Nat} {F : Function} {prem : List Term} (hF : P.functions[g]? = some F)
    (hnd : (F.params.map (·.1)).Nodup) (hv : (Law.totalOf F g prem).sequent.Valid P I) {vs : List Value}
    (hvs : Value.allHaveTy P vs (F.params.map (·.2)) = true)
    (hprem : ∀ p ∈ prem, Truth P I (Env.bind (F.params.map (·.1)) vs) p) : ∃ w, CallEval P I g vs w := by
  have hlen : vs.length = (F.params.map (·.1)).length := by
    rw [Value.allHaveTy_length hvs]; simp
  have := hv _ (wellSorted_bind hnd hvs) (by
    intro a ha
    simp only [Law.sequent, Law.totalOf, List.mem_map] at ha
    obtain ⟨p, hp, rfl⟩ := ha
    exact Atom.truth_holds.mpr (hprem p hp))
  simp only [Law.sequent, Law.totalOf] at this
  have ht := Atom.truth_holds.mp this
  cases ht with
  | bin ha _ _ =>
    cases ha with
    | app hF' hb hargs hl hbody =>
      rw [hF] at hF'; cases hF'; rw [bound_vars hnd hlen hargs] at hl hbody
      exact ⟨_, F, hF, .inl ⟨_, hb, hl, hbody⟩⟩
    | opaqueApp hF' hb hargs =>
      rw [hF] at hF'; cases hF'
      exact ⟨_, F, hF, .inr ⟨hb, rfl⟩⟩

-- an answer shown to keep a premise of its sort hands handed arguments an answer it holds of
theorem keeps_call {I : Interp} {g z : Nat} {p : Term} {F : Function} {prem : List Term}
    (hnd : (F.params.map (·.1)).Nodup) (hp : p.varsIn (· == z) = true)
    (hv : (Law.keepsOf F g z p prem).sequent.Valid P I) {vs : List Value}
    (hvs : Value.allHaveTy P vs (F.params.map (·.2)) = true)
    (hprem : ∀ q ∈ prem, Truth P I (Env.bind (F.params.map (·.1)) vs) q) {w : Value} (hw : CallEval P I g vs w) :
    Truth P I (Env.bind [z] [w]) p := by
  have hlen : vs.length = (F.params.map (·.1)).length := by
    rw [Value.allHaveTy_length hvs]; simp
  have ht := Law.holds_of_valid hv _ (wellSorted_bind hnd hvs) hprem
  simp only [Law.keepsOf] at ht
  refine (truth_subst hp (fun stk => eval_app_of_call ?_ hw)).mp ht
  have := evalList_vars_fwd (P := P) (I := I) (ρ := Env.bind (F.params.map (·.1)) vs) (stk := stk) F.params
  have hself := map_bind_self (vs := vs) hnd hlen
  rw [List.map_map] at hself
  have he : F.params.map (fun x => Env.bind (F.params.map (·.1)) vs x.1) = vs := hself
  rw [he] at this
  exact this

theorem corr_answer {known : List Sequent} {g g' : Nat} (h : corrOk P M known g g' = true) {F : Function}
    (hF : P.functions[g]? = some F) (hb : F.body = none) (hgg : g' ≠ g) :
    ∃ F', P.functions[g']? = some F' ∧ (F'.params.map (·.1)).Nodup ∧
      (Law.totalOf F' g' (M.handedPremises F.params)).sequent ∈ known ∧
      ∀ z ps, M.handedPred F.result = some (z, ps) → ∀ p ∈ ps,
        (Law.keepsOf F' g' z p (M.handedPremises F.params)).sequent ∈ known := by
  unfold corrOk at h
  rw [hF] at h
  split at h
  · rename_i F₀ F' hF₀ hF'
    cases hF₀
    simp only [Bool.and_eq_true, hb] at h
    obtain ⟨_, h⟩ := h
    have hne : (g' == g) = false := by simpa using hgg
    simp only [hne, Bool.false_eq_true, ite_false, Bool.and_eq_true, decide_eq_true_eq] at h
    obtain ⟨⟨hnd, htot⟩, hkeep⟩ := h
    refine ⟨F', hF', hnd, known_of_any htot, fun z ps hp q hq => ?_⟩
    rw [hp] at hkeep
    simp only [List.all_eq_true] at hkeep
    exact known_of_any (hkeep q hq)
  · cases h

section
variable {known : List Sequent} {I : Interp}

-- what the answers of carriers owe: the function standing for each, total at handed arguments and
-- handing a handed answer back, read back and forth
theorem instInterp_call (hP : P.wellTyped = true) (hI : I.WellTyped P) (hd : dataOk P M = true)
    (hcorr : ∀ g g', M.fns.lookup g = some g' → corrOk P M known g g' = true)
    (hknown : ∀ L ∈ known, L.Valid P I) (hh : handedOk P M known = true) {C : Ty → Value → Value → Prop}
    (hC1 : ∀ τ x v, C τ x v → rOf P (Handed P I M) τ x = v)
    (hC2 : ∀ d τ w, M.carriers.lookup d = some τ → Value.hasTy P w τ = true →
      HandedAt M (Handed P I M) (.data d) w → C τ (eCode w) w)
    (hC4 : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Value.hasTy P x (.data d) = true →
      Value.hasTy P v τ = true)
    (hC5 : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Handed P I M τ v) :
    ∀ g g' F xs vs, M.fns.lookup g = some g' → g' ≠ g → P.functions[g]? = some F → F.body = none →
      IRelL P M C (F.params.map (·.2)) xs vs → Value.allHaveTy P xs (F.params.map (·.2)) = true →
        (∃ w, CallEval P I g' vs w) ∧ ∀ w, CallEval P I g' vs w →
          IRel P M C F.result ((instInterp P M I).opaqueFn g xs) w := by
  intro g g' F xs vs hg hgg hF hb hl hxs
  obtain ⟨F₀, F', hF₀, hF', hpar, hres, _, _⟩ := corr_get (hcorr _ _ hg)
  rw [hF] at hF₀; cases hF₀
  obtain ⟨F'', hF'', hnd, hmem, hkeep⟩ := corr_answer (hcorr _ _ hg) hF hb hgg
  rw [hF'] at hF''; cases hF''
  have hvs : Value.allHaveTy P vs (F'.params.map (·.2)) = true := by
    rw [hpar, params_tys]; exact relL_typed hd hC4 hl hxs
  have hnd' : (F.params.map (·.1)).Nodup := by rw [hpar, params_names] at hnd; exact hnd
  have hprem : ∀ p ∈ M.handedPremises F.params, Truth P I (Env.bind (F'.params.map (·.1)) vs) p := by
    rw [hpar, params_names]; exact handed_premises hh hC5 hnd' hl
  have hdec := relL_dec hC1 hl
  subst hdec
  have hex := total_call hF' hnd (hknown _ hmem) hvs hprem
  refine ⟨hex, fun w hw => ?_⟩
  rw [instInterp_answer hg hgg hF hb xs hex]
  have hchoose : Classical.choose hex = w := CallEval.det (Classical.choose_spec hex) hw
  rw [hchoose]
  have hwt := CallEval.typed hP hI hF' hvs hw
  rw [hres] at hwt
  refine enc_rel hd (handedOk_free hh) hC2 w F.result hwt ?_
  intro e hpred
  obtain ⟨z, ps⟩ := e
  have hvars := handedOk_vars hh hpred
  obtain ⟨d, τ, t, hrd, hc', hl'⟩ := handedPred_some hpred
  rw [hrd, InstMap.ty_carrier hc']
  intro z' ps' t' hl''
  rw [hl'] at hl''; cases hl''
  intro p hp
  exact keeps_call hnd (hvars p hp) (hknown _ (hkeep z ps hpred p hp)) hvs hprem hw

-- a domain's predicate holds exactly where the instance's call answers, and its answering function is that answer
theorem instInterp_part (hP : P.wellTyped = true) (hI : I.WellTyped P) (hd : dataOk P M = true)
    (hknown : ∀ L ∈ known, L.Valid P I) (hh : handedOk P M known = true) (hdom : domainsOk P M = true)
    {C : Ty → Value → Value → Prop}
    (hC1 : ∀ τ x v, C τ x v → rOf P (Handed P I M) τ x = v)
    (hC2 : ∀ d τ w, M.carriers.lookup d = some τ → Value.hasTy P w τ = true →
      HandedAt M (Handed P I M) (.data d) w → C τ (eCode w) w)
    (hC4 : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Value.hasTy P x (.data d) = true →
      Value.hasTy P v τ = true)
    (hC5 : ∀ d τ x v, M.carriers.lookup d = some τ → C τ x v → Handed P I M τ v) :
    ∀ g g' F F' b D o xs vs, M.fns.lookup g = some g' → P.functions[g]? = some F →
      P.functions[g']? = some F' → F'.params = F.params.map (fun p => (p.1, M.ty p.2)) → F'.result = M.ty F.result →
      F.body = some b → partialOk P M known F F' g g' b = true →
      M.domains.lookup g = some (D, o) → IRelL P M C (F.params.map (·.2)) xs vs →
      Value.allHaveTy P xs (F.params.map (·.2)) = true →
      ((instInterp P M I).opaqueFn D xs = .bool true ↔ ∃ w, CallEval P I g' vs w) ∧
        ∀ w, CallEval P I g' vs w → IRel P M C F.result ((instInterp P M I).opaqueFn o xs) w := by
  intro g g' F F' b D o xs vs hg hF hF' hpar hres _ hpart hdo hl hxs
  obtain ⟨hfD, hfo, hpD, hpo, F₁, _, _, hF₁, _, _, _, _, _, _, _, _, _⟩ := domainsOk_get hdom hdo
  rw [hF] at hF₁; cases hF₁
  obtain ⟨_, hnd, D', o', hdo', _, hkeep⟩ := partialOk_get hpart
  rw [hdo] at hdo'; cases hdo'
  have haD : M.answer P D = false := by simp [InstMap.answer, hfD]
  have hao : M.answer P o = false := by simp [InstMap.answer, hfo]
  have hdec := relL_dec hC1 hl
  subst hdec
  obtain ⟨hiff, _⟩ := instInterp_domain (I := I) haD hpD hg hF xs
  refine ⟨hiff, fun w hw => ?_⟩
  obtain ⟨hyes, _⟩ := instInterp_answering (I := I) hao hpo hg hF xs
  have hex : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F.params.map (·.2))) w := ⟨w, hw⟩
  rw [hyes hex]
  have hchoose : Classical.choose hex = w := CallEval.det (Classical.choose_spec hex) hw
  rw [hchoose]
  have hvs : Value.allHaveTy P (decL P M (Handed P I M) xs (F.params.map (·.2))) (F'.params.map (·.2)) = true := by
    rw [hpar, params_tys]; exact relL_typed hd hC4 hl hxs
  have hnd' : (F.params.map (·.1)).Nodup := by rw [hpar, params_names] at hnd; exact hnd
  have hwt := CallEval.typed hP hI hF' hvs hw
  rw [hres] at hwt
  refine enc_rel hd (handedOk_free hh) hC2 w F.result hwt ?_
  intro e hpred
  obtain ⟨z, ps⟩ := e
  have hvars := handedOk_vars hh hpred
  obtain ⟨d, τ, t, hrd, hc', hl'⟩ := handedPred_some hpred
  rw [hrd, InstMap.ty_carrier hc']
  intro z' ps' t' hl''
  rw [hl'] at hl''; cases hl''
  intro p hp
  -- handed arguments and a call that answers: the premises the keeping law was shown under
  have hprem : ∀ q ∈ M.handedPremises F.params ++ [Law.definedCall F' g'],
      Truth P I (Env.bind (F'.params.map (·.1)) (decL P M (Handed P I M) xs (F.params.map (·.2)))) q := by
    intro q hq
    rcases List.mem_append.mp hq with hq | hq
    · rw [hpar, params_names]; exact handed_premises hh hC5 hnd' hl q hq
    · simp only [List.mem_singleton] at hq
      subst hq
      have hlen : (decL P M (Handed P I M) xs (F.params.map (·.2))).length = (F'.params.map (·.1)).length := by
        rw [Value.allHaveTy_length hvs]; simp
      have hself := map_bind_self (vs := decL P M (Handed P I M) xs (F.params.map (·.2))) hnd hlen
      rw [List.map_map] at hself
      have hargs := evalList_vars_fwd (P := P) (I := I)
        (ρ := Env.bind (F'.params.map (·.1)) (decL P M (Handed P I M) xs (F.params.map (·.2)))) (stk := []) F'.params
      have he : F'.params.map (fun x => Env.bind (F'.params.map (·.1)) (decL P M (Handed P I M) xs (F.params.map (·.2))) x.1) =
          decL P M (Handed P I M) xs (F.params.map (·.2)) := hself
      rw [he] at hargs
      have hcall := eval_app_of_call (ty := F'.result) hargs hw
      simp only [Law.definedCall, Truth]
      exact Eval.bin hcall hcall (applyBin_eq_some _ _ _ _) |> fun h => by simpa using h
  exact keeps_call hnd (hvars p hp) (hknown _ (known_of_any (hkeep z ps hpred p hp))) hvs hprem hw

theorem instInterp_typed (hP : P.wellTyped = true) (hI : I.WellTyped P) (hd : dataOk P M = true)
    (hh : handedOk P M known = true) (hcorr : ∀ g g', M.fns.lookup g = some g' → corrOk P M known g g' = true)
    (hknown : ∀ L ∈ known, L.Valid P I) (hdom : domainsOk P M = true) : (instInterp P M I).WellTyped P := by
  intro g F xs hF hb hxs
  cases ha : M.answer P g with
  | false =>
    cases hp : M.partOf g with
    | none => rw [instInterp_outside ha hp]; exact hI _ _ _ hF hb hxs
    | some e =>
      obtain ⟨g₀, isDomain⟩ := e
      obtain ⟨D, o, hmem, hno⟩ := partOf_some hp
      obtain ⟨hdo, g', hg⟩ := domainsOk_mem hdom hmem
      obtain ⟨_, _, hpD, hpo, F₀, FD, Fo, hF₀, hFD, hFo, _, _, hrD, hro, _, hpo', hw⟩ := domainsOk_get hdom hdo
      obtain ⟨F₁, F', hF₁, hF', hpar, hres, _, _⟩ := corr_get (hcorr _ _ hg)
      rw [hF₀] at hF₁; cases hF₁
      cases isDomain with
      | true =>
        -- the predicate: its value is a `bool`
        have hgD : g = D := by
          rcases hno with h | rfl
          · exact h
          · rw [hpo] at hp; cases hp
        subst hgD
        rw [hFD] at hF; cases hF
        obtain ⟨_, b, hb'⟩ := instInterp_domain (I := I) ha hpD hg hF₀ xs
        rw [hb', hrD]; rfl
      | false =>
        have hgo : g = o := by
          rcases hno with rfl | h
          · rw [hpD] at hp; cases hp
          · exact h
        subst hgo
        rw [hFo] at hF; cases hF
        rw [hro]
        have hxs' : Value.allHaveTy P xs (F₀.params.map (·.2)) = true := by rw [← hpo']; exact hxs
        obtain ⟨hyes, hno'⟩ := instInterp_answering (I := I) ha hpo hg hF₀ xs
        by_cases hex : ∃ w, CallEval P I g' (decL P M (Handed P I M) xs (F₀.params.map (·.2))) w
        · rw [hyes hex]
          have hvs : Value.allHaveTy P (decL P M (Handed P I M) xs (F₀.params.map (·.2))) (F'.params.map (·.2)) = true := by
            rw [hpar, params_tys]; exact decL_typed hd _ _ hxs'
          have hwt := CallEval.typed hP hI hF' hvs (Classical.choose_spec hex)
          rw [hres] at hwt
          exact enc_typed hd _ _ hwt
        · rw [hno' hex]; exact wit_typed hw
  | true =>
    unfold InstMap.answer at ha
    split at ha
    · rename_i g' F₀ hg hF₀
      rw [hF] at hF₀; cases hF₀
      simp only [Bool.and_eq_true, Option.isNone_iff_eq_none, bne_iff_ne, ne_eq] at ha
      obtain ⟨F₀, F₁, hF₀, hF₁, hpar, hres, _, _⟩ := corr_get (hcorr _ _ hg)
      rw [hF] at hF₀; cases hF₀
      obtain ⟨F₂, hF₂, hnd, hmem, _⟩ := corr_answer (hcorr _ _ hg) hF ha.1 ha.2
      rw [hF₁] at hF₂; cases hF₂
      have hvs : Value.allHaveTy P (decL P M (Handed P I M) xs (F.params.map (·.2))) (F₁.params.map (·.2)) = true := by
        rw [hpar, params_tys]; exact decL_typed hd _ _ hxs
      have hnd' : (F.params.map (·.1)).Nodup := by rw [hpar, params_names] at hnd; exact hnd
      have hprem : ∀ p ∈ M.handedPremises F.params,
          Truth P I (Env.bind (F₁.params.map (·.1)) (decL P M (Handed P I M) xs (F.params.map (·.2)))) p := by
        rw [hpar, params_names]
        exact handed_premises (C := CR P (Handed P I M)) hh
          (fun _ _ x _ hc hv => by rw [hv]; exact rOf_handed (handed_exists hP hI hd hh hknown hc) x) hnd'
          (decL_rel hd xs _ hxs)
      have hex := total_call hF₁ hnd (hknown _ hmem) hvs hprem
      rw [instInterp_answer hg ha.2 hF ha.1 xs hex]
      have hwt := CallEval.typed hP hI hF₁ hvs (Classical.choose_spec hex)
      rw [hres] at hwt
      exact enc_typed hd _ _ hwt
    · cases ha
end

-- two readings agreeing on every intrinsic a closed set of functions reaches evaluate its terms alike
mutual
  theorem eval_congr {I I' : Interp} {S : List Nat} (hS : closedIn P S (Term.callsIn S) = true)
      (hagree : ∀ g ∈ S, I.opaqueFn g = I'.opaqueFn g) {ρ : Env} {stk : Stack} {t : Term} {v : Value}
      (h : Eval P I ρ stk t v) : t.callsIn S = true → Eval P I' ρ stk t v :=
    match h with
    | .var => fun _ => .var
    | .field hs hf => fun _ => .field hs hf
    | .int => fun _ => .int
    | .bool => fun _ => .bool
    | .ctor ha => fun hc => .ctor (evalList_congr hS hagree ha (by simpa [Term.callsIn] using hc))
    | .app (fn := fn) (body := body) hF hb ha hl hbody => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        have hbc : body.callsIn S = true := by
          have := hS
          simp only [closedIn, List.all_eq_true] at this
          have := this fn (by simpa using hc.1)
          simp only [hF, hb] at this
          exact this
        exact .app hF hb (evalList_congr hS hagree ha hc.2) hl (eval_congr hS hagree hbody hbc)
    | .opaqueApp (fn := fn) hF hb ha => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        rw [hagree fn (by simpa using hc.1)]
        exact .opaqueApp hF hb (evalList_congr hS hagree ha hc.2)
    | .matchArm hs ha harm => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        refine .matchArm (eval_congr hS hagree hs hc.1) ha (eval_congr hS hagree harm ?_)
        exact callsInList_get hc.2 ha
    | .iteTrue ht hh => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        exact .iteTrue (eval_congr hS hagree ht hc.1.1) (eval_congr hS hagree hh hc.1.2)
    | .iteFalse ht hh => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        exact .iteFalse (eval_congr hS hagree ht hc.1.1) (eval_congr hS hagree hh hc.2)
    | .un ha e => fun hc => .un (eval_congr hS hagree ha (by simpa [Term.callsIn] using hc)) e
    | .bin ha hb e => fun hc => by
        simp only [Term.callsIn, Bool.and_eq_true] at hc
        exact .bin (eval_congr hS hagree ha hc.1) (eval_congr hS hagree hb hc.2) e

  theorem evalList_congr {I I' : Interp} {S : List Nat} (hS : closedIn P S (Term.callsIn S) = true)
      (hagree : ∀ g ∈ S, I.opaqueFn g = I'.opaqueFn g) {ρ : Env} {stk : Stack} {ts : List Term}
      {vs : List Value} (h : EvalList P I ρ stk ts vs) : Term.callsInList S ts = true → EvalList P I' ρ stk ts vs :=
    match h with
    | .nil => fun _ => .nil
    | .cons h₁ h₂ => fun hc => by
        simp only [Term.callsInList, Bool.and_eq_true] at hc
        exact .cons (eval_congr hS hagree h₁ hc.1) (evalList_congr hS hagree h₂ hc.2)

  theorem callsInList_get {S : List Nat} : ∀ {ts : List Term}, Term.callsInList S ts = true →
      ∀ {i : Nat} {t : Term}, ts[i]? = some t → t.callsIn S = true
    | [], _, _, _, h => by simp at h
    | t :: ts, h, i, u, hu => by
      simp only [Term.callsInList, Bool.and_eq_true] at h
      cases i with
      | zero => simp at hu; subst hu; exact h.1
      | succ i => simp at hu; exact callsInList_get h.2 hu
end

theorem holds_congr {I I' : Interp} {S : List Nat} (hS : closedIn P S (Term.callsIn S) = true)
    (hagree : ∀ g ∈ S, I.opaqueFn g = I'.opaqueFn g) {a : Law} (hc : a.terms.all (Term.callsIn S) = true)
    (h : a.Holds P I) : a.Holds P I' := by
  simp only [Law.terms, List.all_cons, Bool.and_eq_true, List.all_eq_true] at hc
  intro ρ hρ hp
  exact eval_congr hS hagree (h ρ hρ fun p hp' =>
    eval_congr hS (fun g hg => (hagree g hg).symm) (hp p hp') (hc.2 p hp')) hc.1

theorem wellFormed_parts {L : Law} (h : L.wellFormed P = true) :
    (L.params.map (·.1)).Nodup ∧ typeOf P (paramCtx L.params) [] L.claim = some .bool ∧
      ∀ p ∈ L.premises, typeOf P (paramCtx L.params) [] p = some .bool := by
  simp only [Law.wellFormed, Bool.and_eq_true, decide_eq_true_eq, List.all_cons, List.all_eq_true,
    beq_iff_eq] at h
  exact ⟨h.1.1.1, h.2.1, h.2.2⟩

theorem law_inst_parts {G L : Law} (h : G.inst M = some L) :
    L.params = G.params.map (fun p => (p.1, M.ty p.2)) ∧
      (∃ ps, G.premises.mapM (Term.inst M) = some ps ∧ L.premises = M.handedPremises G.params ++ ps) ∧
      G.claim.inst M = some L.claim := by
  unfold Law.inst at h
  split at h
  · rename_i ps c hps hc; cases h; exact ⟨rfl, ⟨ps, hps, rfl⟩, hc⟩
  · cases h

-- an assumption's instance, or that the instance's call has a value where it claims a domain
theorem law_instAssumed_parts {A A' : Law} (h : A.instAssumed M P = some A') :
    A'.params = A.params.map (fun p => (p.1, M.ty p.2)) ∧
      (∃ ps, A.premises.mapM (Term.inst M) = some ps ∧ A'.premises = M.handedPremises A.params ++ ps) ∧
      (A.claim.inst M = some A'.claim ∨
        ∃ D args g g' F args', A.claim = .app D .bool args ∧ M.partOf D = some (g, true) ∧
          Term.instList M args = some args' ∧ M.fns.lookup g = some g' ∧ P.functions[g]? = some F ∧
          A'.claim = .bin .eq .bool (M.ty F.result) (.app g' (M.ty F.result) args') (.app g' (M.ty F.result) args')) := by
  have plain : A.inst M = some A' → A'.params = A.params.map (fun p => (p.1, M.ty p.2)) ∧
      (∃ ps, A.premises.mapM (Term.inst M) = some ps ∧ A'.premises = M.handedPremises A.params ++ ps) ∧
      A.claim.inst M = some A'.claim := law_inst_parts
  unfold Law.instAssumed at h
  split at h
  · rename_i D args hcl
    split at h
    · rename_i g premises args' hpD hps hargs
      split at h
      · rename_i g' F hg hF
        cases h
        exact ⟨rfl, ⟨premises, hps, rfl⟩, .inr ⟨D, args, g, g', F, args', hcl, hpD, hargs, hg, hF, rfl⟩⟩
      · cases h
    · obtain ⟨hp, hps, hc⟩ := plain h; exact ⟨hp, hps, .inl hc⟩
  · obtain ⟨hp, hps, hc⟩ := plain h; exact ⟨hp, hps, .inl hc⟩

-- an environment of the carrier's sorts read at the instance, a parameter at a time
noncomputable def envDec (P : Program) (M : InstMap) (Hd : Ty → Value → Prop) (params : List (Nat × Ty)) (ρ : Env) :
    Env :=
  fun i => match params.lookup i with
    | some ty => dec P M Hd (ρ i) ty
    | none => ρ i

def envEnc (P : Program) (M : InstMap) (params : List (Nat × Ty)) (σ : Env) : Env :=
  fun i => match params.lookup i with
    | some ty => enc P M (σ i) ty
    | none => σ i

theorem wellSorted_inst {params : List (Nat × Ty)} {σ : Env} (hnd : (params.map (·.1)).Nodup)
    {i : Nat} {ty : Ty} (hi : params.lookup i = some ty)
    (h : Env.wellSorted P σ (params.map fun p => (p.1, M.ty p.2))) : Value.hasTy P (σ i) (M.ty ty) = true :=
  h (i, M.ty ty) (List.mem_map.mpr ⟨(i, ty), mem_of_lookup hi, rfl⟩)

-- what `instCheck` says, by name
structure InstFacts (P : Program) (axioms : List Law) (known : List Sequent) (G : Law) (M : InstMap)
    (stated : Law) (strict byAxioms : List Nat) : Prop where
  hP : P.wellTyped = true
  hG : G.wellFormed P = true
  hA : ∀ A ∈ G.assumptions, A.wellFormed P = true
  data : dataOk P M = true
  handed : handedOk P M known = true
  dom : domainsOk P M = true
  corr : ∀ g g', M.fns.lookup g = some g' → corrOk P M known g g' = true
  stated : ∃ L, G.inst M = some L ∧ L.sameStatement stated = true
  assumed : ∀ A ∈ G.assumptions, A.terms.all (Term.eqFree M strict) = true ∧
    ∃ A', A.instAssumed M P = some A' ∧ A'.sequent ∈ known
  closedStrict : closedIn P strict (Term.eqFree M strict) = true
  axiomsIn : ∀ A ∈ axioms, A.terms.all (Term.callsIn byAxioms) = true
  closedAxioms : closedIn P byAxioms (Term.callsIn byAxioms) = true
  avoid : ∀ g ∈ byAxioms, M.answer P g = false ∧ M.partOf g = none

theorem instCheck_facts {axioms : List Law} {known : List Sequent} {G : Law} {stated : Law}
    (h : instCheck P axioms known G M stated = true) :
    ∃ strict byAxioms, InstFacts P axioms known G M stated strict byAxioms := by
  unfold instCheck at h
  simp only [Bool.and_eq_true, List.all_eq_true] at h
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨hP, hG⟩, hA⟩, hd⟩, hh⟩, hdom⟩, hc⟩, hs⟩, ha⟩, hcs⟩, hax⟩, hca⟩, hav⟩ := h
  refine ⟨_, _, ⟨hP, hG, hA, hd, hh, hdom, fun g g' hg => hc (g, g') (mem_of_lookup' hg), ?_, fun A hA' => ?_, hcs,
    fun A hA' => List.all_eq_true.mpr (hax A hA'), hca, fun g hg => by simpa using hav g hg⟩⟩
  · split at hs
    · rename_i L hL; exact ⟨L, hL, hs⟩
    · cases hs
  · have := ha A hA'
    refine ⟨List.all_eq_true.mpr this.1, ?_⟩
    split at this
    · rename_i A' hA''; exact ⟨A', hA'', known_of_any this.2⟩
    · exact absurd this.2 (by simp)

-- the transfer: a law proven for every reading of its carriers holds at an instance
theorem instance_sound {axioms : List Law} {known : List Sequent} {G : Law} {stated : Law}
    (hc : instCheck P axioms known G M stated = true)
    (hG : ∀ I', I'.WellTyped P → (∀ a ∈ axioms, a.Holds P I') → G.HoldsAssuming P I')
    {I : Interp} (hI : I.WellTyped P) (hax : ∀ a ∈ axioms, a.Holds P I) (hknown : ∀ L ∈ known, L.Valid P I) :
    stated.Holds P I := by
  obtain ⟨strict, byAxioms, hf⟩ := instCheck_facts hc
  let Ie := instInterp P M I
  let Hd := Handed P I M
  have hIe : Ie.WellTyped P := instInterp_typed hf.hP hI hf.data hf.handed hf.corr hknown hf.dom
  have hfree : HandedFree P M := handedOk_free hf.handed
  have hex : ∀ {d τ}, M.carriers.lookup d = some τ → ∃ v, Value.hasTy P v τ = true ∧ Hd τ v :=
    fun hc => handed_exists hf.hP hI hf.data hf.handed hknown hc
  -- the axioms hold of the carrier's reading: they reach no carrier's answer
  have haxIe : ∀ a ∈ axioms, a.Holds P Ie := fun a ha =>
    holds_congr hf.closedAxioms (fun g hg => (instInterp_outside (hf.avoid g hg).1 (hf.avoid g hg).2).symm) (hf.axiomsIn a ha) (hax a ha)
  have hsame : ∀ g F, M.fns.lookup g = some g → P.functions[g]? = some F → F.body = none →
      Ie.opaqueFn g = I.opaqueFn g := fun g F hg hF _ =>
    instInterp_outside (by simp [InstMap.answer, hg, hF]) (partOf_mapped hf.dom hg)
  -- the assumptions hold there, read through the retraction, every carrier value read back handed
  have hsimR : SimOk P M known I Ie (CR P Hd) true strict :=
    { hP := hf.hP, hI := hI, hIe := hIe, data := hf.data, corr := hf.corr, same := hsame
      call := instInterp_call hf.hP hI hf.data hf.corr hknown hf.handed (fun _ _ _ h => h.symm)
        (fun _ _ _ hc hw hh => (rOf_eCode hw (handed_of_at hc hh)).symm)
        (fun d τ x v hcar hv _ => by
          obtain ⟨_, _, _, hw⟩ := dataOk_carrier hf.data hcar
          rw [hv]; exact rOf_typed hw x)
        (fun _ _ x _ hc hv => by rw [hv]; exact rOf_handed (hex hc) x)
      typedC := fun d τ x v hcar hv _ => by
        obtain ⟨_, _, _, hw⟩ := dataOk_carrier hf.data hcar
        rw [hv]; exact rOf_typed hw x
      bij := fun h => by cases h
      closed := fun _ => hf.closedStrict
      dom := hf.dom
      part := instInterp_part hf.hP hI hf.data hknown hf.handed hf.dom (fun _ _ _ h => h.symm)
        (fun _ _ _ hc hw hh => (rOf_eCode hw (handed_of_at hc hh)).symm)
        (fun d τ x v hcar hv _ => by
          obtain ⟨_, _, _, hw⟩ := dataOk_carrier hf.data hcar
          rw [hv]; exact rOf_typed hw x)
        (fun _ _ x _ hc hv => by rw [hv]; exact rOf_handed (hex hc) x) }
  have hassumed : ∀ A ∈ G.assumptions, A.Holds P Ie := by
    intro A hA ρ hρ hprem
    obtain ⟨hnd, hclaim, hprems⟩ := wellFormed_parts (hf.hA A hA)
    obtain ⟨hfree', A', hA', hmem⟩ := hf.assumed A hA
    simp only [Law.terms, List.all_cons, Bool.and_eq_true, List.all_eq_true] at hfree'
    obtain ⟨hpar, ⟨ps, hps, hprs⟩, hcl⟩ := law_instAssumed_parts hA'
    let σ := envDec P M Hd A.params ρ
    have hρt : Env.typed P (paramCtx A.params) ρ := Env.typed_of_wellSorted hρ
    have hrel : ∀ i τ, paramCtx A.params i = some τ → IRel P M (CR P Hd) τ (ρ i) (σ i) := fun i τ hi => by
      simp only [σ, envDec, paramCtx] at hi ⊢
      rw [hi]; exact dec_rel hf.data _ _ (hρ _ (mem_of_lookup hi))
    have hσ : Env.wellSorted P σ A'.params := by
      rw [hpar]
      intro p hp
      obtain ⟨⟨i, ty⟩, hmem', rfl⟩ := List.mem_map.mp hp
      have hi := lookup_of_mem_nodup hnd hmem'
      simp only [σ, envDec, hi]
      exact dec_typed hf.data _ _ (hρ _ hmem')
    have hv := Law.holds_of_valid (hknown _ hmem) σ hσ (fun p' hp' => by
      rw [hprs] at hp'
      rcases List.mem_append.mp hp' with hp' | hp'
      · -- a parameter of a handed carrier's sort, read back handed
        simp only [InstMap.handedPremises, List.mem_flatMap] at hp'
        obtain ⟨⟨i, ty⟩, hmem', hp'⟩ := hp'
        obtain ⟨z, ps, q, hpred, hq, rfl⟩ := mem_handedAt hp'
        have hvars := handedOk_vars hf.handed hpred q hq
        obtain ⟨d, τ, t, rfl, hcar, hl⟩ := handedPred_some hpred
        refine (truth_subst hvars (fun stk => .var)).mpr ?_
        have hi := lookup_of_mem_nodup hnd hmem'
        have hσi : σ i = rOf P Hd τ (ρ i) := by simp only [σ, envDec, hi]; exact dec_carrier hcar
        rw [hσi]
        exact rOf_handed (hex hcar) _ z ps t hl q hq
      · obtain ⟨p, hp, hpi⟩ := mapM_mem_rev hps p' hp'
        obtain ⟨v, hv, hr⟩ := sim_fwd hsimR (hprem p hp) (hprems p hp) hpi hrel .nil hρt Stack.typed_nil
          (fun _ => hfree'.2 p hp)
        rw [← rel_plain rfl hr] at hv; exact hv)
    rcases hcl with hcl | ⟨D, args, g, g', F, args', hclA, hpD, hargs', hg, hF, hcl⟩
    · obtain ⟨x, hx, hr⟩ := sim_bwd hsimR hv hclaim hcl hrel .nil hρt Stack.typed_nil (fun _ => hfree'.1)
      rw [rel_plain rfl hr] at hx; exact hx
    · -- the instance's call answers at the arguments read back, which is where the predicate holds
      rw [hcl] at hv
      obtain ⟨w, hw⟩ : ∃ w, Eval P I σ [] (.app g' (M.ty F.result) args') w := by
        cases hv with
        | bin ha _ _ => exact ⟨_, ha⟩
      obtain ⟨vs, hvs, hcall⟩ := eval_app_inv hw
      rw [hclA] at hclaim hfree'
      obtain ⟨FD, hFD, hargsT, _, _⟩ := ty_app hclaim
      simp only [Term.eqFree, Bool.and_eq_true] at hfree'
      obtain ⟨xs, hxs, hl⟩ := sim_bwdList hsimR hvs hargsT hargs' hrel .nil hρt Stack.typed_nil (fun _ => hfree'.1.2)
      obtain ⟨D₀, o, hmem, hno⟩ := partOf_some hpD
      obtain ⟨hdo, _⟩ := domainsOk_mem hf.dom hmem
      obtain ⟨hfD, _, _, hpo, F₁, FD₁, _, hF₁, hFD₁, _, hbD, _, _, _, hpar', _, _⟩ := domainsOk_get hf.dom hdo
      rw [hF] at hF₁; cases hF₁
      have hDD : D = D₀ := by
        rcases hno with h | h
        · exact h
        · subst h; rw [hpo] at hpD; cases hpD
      subst hDD
      rw [hFD₁] at hFD; cases hFD
      have hl' : IRelL P M (CR P Hd) (F.params.map (·.2)) xs vs := by rw [← hpar']; exact hl
      have hdec := relL_dec (Hd := Hd) (fun _ _ _ h => h.symm) hl'
      have haD : M.answer P D = false := by simp [InstMap.answer, hfD]
      obtain ⟨hiff, _⟩ := instInterp_domain (I := I) haD hpD hg hF xs
      rw [hdec] at hiff
      have htrue := hiff.mpr ⟨w, hcall⟩
      have he : Eval P Ie ρ [] (.app D .bool args) (Ie.opaqueFn D xs) := .opaqueApp hFD₁ hbD hxs
      rw [htrue] at he
      rw [hclA]; exact he
  have hGIe : G.Holds P Ie := hG Ie hIe haxIe hassumed
  -- the law's own premises and claim, read through the encoding of handed values
  have hsimE : SimOk P M known I Ie (CE P Hd) false [] :=
    { hP := hf.hP, hI := hI, hIe := hIe, data := hf.data, corr := hf.corr, same := hsame
      call := instInterp_call hf.hP hI hf.data hf.corr hknown hf.handed
        (fun _ _ _ h => by rw [h.1]; exact rOf_eCode h.2.1 h.2.2)
        (fun _ _ _ hc hw hh => ⟨rfl, hw, handed_of_at hc hh⟩) (fun _ _ _ _ _ h _ => h.2.1)
        (fun _ _ _ _ _ h => h.2.2)
      typedC := fun _ _ _ _ _ h _ => h.2.1
      bij := fun _ τ x v y w h₁ h₂ => by
        rw [h₁.1, h₂.1]
        exact ⟨eCode_inj, fun h => by rw [h]⟩
      closed := fun h => by cases h
      dom := hf.dom
      part := instInterp_part hf.hP hI hf.data hknown hf.handed hf.dom
        (fun _ _ _ h => by rw [h.1]; exact rOf_eCode h.2.1 h.2.2)
        (fun _ _ _ hc hw hh => ⟨rfl, hw, handed_of_at hc hh⟩) (fun _ _ _ _ _ h _ => h.2.1)
        (fun _ _ _ _ _ h => h.2.2) }
  obtain ⟨L, hL, hsame'⟩ := hf.stated
  simp only [Law.sameStatement, Bool.and_eq_true, beq_iff_eq] at hsame'
  obtain ⟨⟨hpars, hprs⟩, hcls⟩ := hsame'
  have hprs := Term.eq_of_beqList hprs
  have hcls := Term.eq_of_beq hcls
  obtain ⟨hpar, ⟨ps, hps, hLprs⟩, hcl⟩ := law_inst_parts hL
  obtain ⟨hnd, hclaim, hprems⟩ := wellFormed_parts hf.hG
  intro σ hσ hprem
  rw [← hpars, hpar] at hσ
  -- a parameter of a handed carrier's sort is handed, as the instance's premises say
  have hhanded : ∀ i ty, (i, ty) ∈ G.params → HandedAt M Hd ty (σ i) := by
    intro i ty hmem e hpred
    obtain ⟨z, ps⟩ := e
    have hvars := handedOk_vars hf.handed hpred
    have hp : ∀ q ∈ ps, q.subst (single z (.var i (M.ty ty))) ∈ stated.premises := fun q hq => by
      rw [← hprs, hLprs]
      apply List.mem_append_left
      simp only [InstMap.handedPremises, List.mem_flatMap]
      exact ⟨(i, ty), hmem, by simp only [InstMap.handedAt, hpred]; exact List.mem_map.mpr ⟨q, hq, rfl⟩⟩
    obtain ⟨d, τ, t, rfl, hcar, hl⟩ := handedPred_some hpred
    rw [InstMap.ty_carrier hcar]
    intro z' ps' t' hl'
    rw [hl] at hl'; cases hl'
    intro q hq
    exact (truth_subst (hvars q hq) (fun stk => .var)).mp (hprem _ (hp q hq))
  let ρ := envEnc P M G.params σ
  have hrel : ∀ i τ, paramCtx G.params i = some τ → IRel P M (CE P Hd) τ (ρ i) (σ i) := fun i τ hi => by
    simp only [ρ, envEnc, paramCtx] at hi ⊢
    rw [hi]
    exact enc_rel hf.data hfree (fun _ _ _ hc hw hh => ⟨rfl, hw, handed_of_at hc hh⟩) _ _ (wellSorted_inst hnd hi hσ)
      (hhanded i τ (mem_of_lookup hi))
  have hρ : Env.wellSorted P ρ G.params := by
    intro p hp
    have hi := lookup_of_mem_nodup hnd hp
    simp only [ρ, envEnc, hi]
    exact enc_typed hf.data _ _ (wellSorted_inst hnd hi hσ)
  have hρt : Env.typed P (paramCtx G.params) ρ := Env.typed_of_wellSorted hρ
  have hGρ := hGIe ρ hρ (fun p hp => by
    obtain ⟨p', hp', hpi⟩ := mapM_mem hps p hp
    have hp'' : p' ∈ stated.premises := by rw [← hprs, hLprs]; exact List.mem_append_right _ hp'
    obtain ⟨x, hx, hr⟩ := sim_bwd hsimE (hprem p' hp'') (hprems p hp) hpi hrel .nil hρt Stack.typed_nil
      (fun h => by cases h)
    rw [rel_plain rfl hr] at hx; exact hx)
  obtain ⟨v, hv, hr⟩ := sim_fwd hsimE hGρ hclaim hcl hrel .nil hρt Stack.typed_nil (fun h => by cases h)
  rw [← rel_plain rfl hr, hcls] at hv
  exact hv

end EchoKernel
