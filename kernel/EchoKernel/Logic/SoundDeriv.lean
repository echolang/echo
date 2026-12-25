import EchoKernel.Logic.SoundRing
import EchoKernel.Logic.SoundBVAtoms
import EchoKernel.Logic.SoundLinear

/-
every derivation rule, sound on its own: if its premises hold at ρ, so does what it concludes. the
checker's soundness is then a walk that hands each rule what it asks for
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

theorem zip_lookup_mem :
    ∀ {names : List Nat} {args : List Term} {i : Nat} {a : Term},
      (names.zip args).lookup i = some a → a ∈ args
  | [], _, _, _, h => by simp at h
  | _ :: _, [], _, _, h => by simp at h
  | n :: names, b :: args, i, a, h => by
    simp only [List.zip_cons_cons, List.lookup] at h
    by_cases hi : i = n
    · subst hi; simp at h; subst h; exact List.mem_cons_self ..
    · have : (i == n) = false := by simpa using hi
      simp only [this] at h
      exact List.mem_cons_of_mem _ (zip_lookup_mem h)

theorem EvalList.get {ρ : Env} {stk : Stack} :
    ∀ {args : List Term} {vs : List Value}, EvalList P I ρ stk args vs →
      ∀ {j : Nat} {a : Term} {f : Value}, args[j]? = some a → vs[j]? = some f → Eval P I ρ stk a f
  | [], [], _, _, _, _, ha, _ => by simp at ha
  | _ :: _, _ :: _, .cons hv hvs, j, _, _, ha, hf => by
    cases j with
    | zero => simp at ha hf; subst ha; subst hf; exact hv
    | succ j => simp at ha hf; exact EvalList.get hvs ha hf

theorem argsHold_of_evalList {ρ : Env} {args : List Term} {fields : List Value}
    (hsc : Term.scopedList 0 args = true) (h : EvalList P I ρ [] args fields) : ArgsHold P I ρ args fields :=
  ⟨EvalList.length h, fun _ a _ ha hf stk =>
    Eval.closed (Term.scopedList_iff.mp hsc a (List.mem_of_getElem? ha)) (EvalList.get h ha hf)⟩

/-
a parameter list read against arguments: substituting the arguments is evaluating where each
parameter holds its argument's value
-/
theorem subst_params {ρ : Env} {names : List Nat} {args : List Term} {vs : List Value}
    (hsc : Term.scopedList 0 args = true) (hvs : EvalList P I ρ [] args vs) (hlen : names.length ≤ args.length) :
    (∀ i s, substOfList names args i = some s →
      ∀ stk, Eval P I ρ stk s (override ρ names (Env.bind names vs) i)) ∧
    (∀ i, substOfList names args i = none → override ρ names (Env.bind names vs) i = ρ i) := by
  constructor
  · intro i s hs stk
    obtain ⟨w, hw, hev⟩ := zip_lookup_eval hvs hs
    have hc := zip_lookup_some hs
    simp only [override, hc, ite_true, Env.bind, hw, Option.getD_some]
    exact Eval.closed (Term.scopedList_iff.mp hsc s (zip_lookup_mem hs)) hev
  · intro i hs
    simp only [override, zip_lookup_none hlen hs]
    rfl

theorem rule_lemma {vars : List (Nat × Ty)} {L : Sequent} {args : List Term} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars) (hL : L.HoldsAt P I ρ)
    (hnd : (namesOf L.vars).Nodup) (hsc : Term.scopedList 0 args = true)
    (hty : typeOfList P (paramCtx vars) [] args = some (L.vars.map (·.2)))
    (hdef : ∀ a ∈ args, ∃ v, Eval P I ρ [] a v)
    (hprem : ∀ h ∈ L.hyps, (h.subst (substOfList (namesOf L.vars) args)).holds P I ρ) :
    (L.goal.subst (substOfList (namesOf L.vars) args)).holds P I ρ := by
  obtain ⟨ws, hws⟩ := evalList_of_defined hdef
  have hwt := EvalList.typed hP hI hws (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  have hlen : (namesOf L.vars).length ≤ args.length := by
    rw [EvalList.length hws, Value.allHaveTy_length hwt]; simp [namesOf]
  have ⟨hσ, hn⟩ := subst_params (names := namesOf L.vars) hsc hws hlen
  have hsorted : Env.wellSorted P (override ρ (namesOf L.vars) (Env.bind (namesOf L.vars) ws)) L.vars := by
    intro q hq
    have hc : (namesOf L.vars).contains q.1 = true := by
      simp [namesOf]; exact ⟨q.2, hq⟩
    simp only [override, hc, ite_true]
    exact Env.bind_typed hwt q.1 q.2 (lookup_of_mem_nodup hnd hq)
  exact (Atom.holds_subst hσ hn).mpr
    (hL _ hsorted (fun h hm => (Atom.holds_subst hσ hn).mp (hprem h hm)))

theorem rule_rewrite {z : Nat} {template : Atom} {a b : Term} {ρ : Env}
    (hsa : a.scoped 0 = true) (hsb : b.scoped 0 = true) (hab : (Atom.same a b).holds P I ρ)
    (h : (template.subst (single z b)).holds P I ρ) : (template.subst (single z a)).holds P I ρ := by
  have hba : ∀ stk v, Eval P I ρ stk b v → Eval P I ρ stk a v :=
    fun _ v hv => Eval.closed hsa ((hab v).mpr (Eval.closed hsb hv))
  have hab' : ∀ stk v, Eval P I ρ stk a v → Eval P I ρ stk b v :=
    fun _ v hv => Eval.closed hsb ((hab v).mp (Eval.closed hsa hv))
  cases template with
  | defined t =>
    obtain ⟨v, hv⟩ := h
    exact ⟨v, Eval.replace hba hv⟩
  | same t u =>
    intro v
    constructor
    · intro hv; exact Eval.replace hba ((h v).mp (Eval.replace hab' hv))
    · intro hv; exact Eval.replace hba ((h v).mpr (Eval.replace hab' hv))

theorem eval_of_closed {ρ : Env} {t : Term} {fuel : Nat} {v : Value} (hc : closedTerm t = true)
    (h : evalClosed P fuel t = some v) : Eval P I ρ [] t v := by
  simp only [closedTerm, Bool.and_eq_true] at hc
  exact Eval.frame (p := fun _ => false) (fun _ hi => by cases hi) hc.1 (evalClosed_sound h I)

theorem rule_unfold {fn : Nat} {ty : Ty} {args : List Term} {F : Function} {body : Term} {ρ : Env}
    (hF : P.functions[fn]? = some F) (hb : F.body = some body) (hlen : args.length = F.params.length)
    (hsc : Term.scopedList 0 args = true) (hvars : body.varsIn (fun i => (namesOf F.params).contains i) = true)
    (hdef : ∀ a ∈ args, ∃ v, Eval P I ρ [] a v) :
    (Atom.same (.app fn ty args) (body.subst (substOfList (namesOf F.params) args))).holds P I ρ := by
  have key : ∀ vs, EvalList P I ρ [] args vs → ∀ v,
      (Eval P I ρ [] (body.subst (substOfList (namesOf F.params) args)) v ↔
        Eval P I (Env.bind (namesOf F.params) vs) [] body v) := by
    intro vs hvs v
    have ⟨hσ, hn⟩ := subst_params (names := namesOf F.params) hsc hvs (by simp [namesOf, hlen])
    rw [Eval.subst_iff hσ hn]
    have hag : ∀ i, (namesOf F.params).contains i = true →
        override ρ (namesOf F.params) (Env.bind (namesOf F.params) vs) i = Env.bind (namesOf F.params) vs i :=
      fun i hi => by simp only [override, hi, ite_true]
    exact ⟨Eval.frame hag hvars, Eval.frame (fun i hi => (hag i hi).symm) hvars⟩
  intro v
  constructor
  · intro h
    cases h with
    | app hF' hb' hvs _ hbody =>
      rw [hF] at hF'; cases hF'; rw [hb] at hb'; cases hb'
      exact (key _ hvs v).mpr hbody
    | opaqueApp hF' hb' _ => rw [hF] at hF'; cases hF'; rw [hb] at hb'; cases hb'
  · intro h
    obtain ⟨vs, hvs⟩ := evalList_of_defined hdef
    exact .app hF hb hvs (by rw [← EvalList.length hvs, hlen]) ((key vs hvs v).mp h)

theorem rule_matchCtor {ty : Ty} {d c : Nat} {args arms : List Term} {arm : Term} {ρ : Env}
    (harm : arms[c]? = some arm) (hsc : Term.scopedList 0 args = true)
    (hdef : ∀ a ∈ args, ∃ v, Eval P I ρ [] a v) :
    (Atom.same (.match ty (.ctor d c args) arms) (arm.instField 0 args)).holds P I ρ := by
  intro v
  constructor
  · intro h
    cases h with
    | matchArm hs ha hbody =>
      cases hs with
      | ctor hfields =>
        rw [harm] at ha; cases ha
        exact Eval.instField_fwd (argsHold_of_evalList hsc hfields) hbody [] [] rfl
  · intro h
    obtain ⟨fields, hfields⟩ := evalList_of_defined hdef
    exact .matchArm (.ctor hfields) harm
      (Eval.instField_back (argsHold_of_evalList hsc hfields) h [] [] rfl arm rfl)

theorem rule_iteTrue {c t e : Term} {ρ : Env} (hc : (Atom.truth c).holds P I ρ) :
    (Atom.same (.ite c t e) t).holds P I ρ := by
  have hc := Atom.truth_holds.mp hc
  intro v
  constructor
  · intro h
    cases h with
    | iteTrue _ h => exact h
    | iteFalse hf _ => cases Eval.det hc hf
  · intro h; exact .iteTrue hc h

theorem rule_iteFalse {c t e : Term} {ρ : Env} (hc : (Atom.same c (.bool false)).holds P I ρ) :
    (Atom.same (.ite c t e) e).holds P I ρ := by
  have hc : Eval P I ρ [] c (.bool false) := (hc _).mpr .bool
  intro v
  constructor
  · intro h
    cases h with
    | iteTrue ht _ => cases Eval.det hc ht
    | iteFalse _ h => exact h
  · intro h; exact .iteFalse hc h

theorem rule_iteFalse_not {c t e : Term} {ρ : Env} (hc : (Atom.truth (.un .not .bool .bool c)).holds P I ρ) :
    (Atom.same (.ite c t e) e).holds P I ρ := by
  have hn := Atom.truth_holds.mp hc
  have hc : Eval P I ρ [] c (.bool false) := by
    cases hn with
    | un ha happ =>
      rename_i v
      cases v <;> simp [applyUn] at happ
      rename_i b
      cases b
      · exact ha
      · simp at happ
  intro v
  constructor
  · intro h
    cases h with
    | iteTrue ht _ => cases Eval.det hc ht
    | iteFalse _ h => exact h
  · intro h; exact .iteFalse hc h

theorem applyBin_eq_true {ty argTy : Ty} {va vb : Value}
    (h : applyBin .eq ty argTy va vb = some (.bool true)) : va = vb := by
  cases va <;> cases vb <;> simp [applyBin] at h <;> simp_all

theorem applyBin_eq_refl {ty argTy : Ty} (w : Value) : applyBin .eq ty argTy w w = some (.bool true) := by
  cases w <;> simp [applyBin]

theorem rule_eqTrue {ty argTy : Ty} {a b : Term} {ρ : Env}
    (h : (Atom.same (.bin .eq ty argTy a b) (.bool true)).holds P I ρ) : (Atom.same a b).holds P I ρ := by
  have h : Eval P I ρ [] (.bin .eq ty argTy a b) (.bool true) := (h _).mpr .bool
  cases h with
  | bin ha hb happ =>
    cases applyBin_eq_true happ
    intro v
    exact ⟨fun hv => by rw [Eval.det hv ha]; exact hb, fun hv => by rw [Eval.det hv hb]; exact ha⟩

theorem rule_eqRefl {ty argTy : Ty} {t : Term} {ρ : Env} (h : (Atom.defined t).holds P I ρ) :
    (Atom.truth (.bin .eq ty argTy t t)).holds P I ρ := by
  obtain ⟨w, hw⟩ := h
  exact Atom.truth_holds.mpr (.bin hw hw (applyBin_eq_refl w))

-- `if a then b else false` is true only where a is, and then b is too
theorem rule_andElim {a b : Term} {ρ : Env} (h : (Atom.truth (.ite a b (.bool false))).holds P I ρ) (right : Bool) :
    (Atom.truth (if right then b else a)).holds P I ρ := by
  have h := Atom.truth_holds.mp h
  apply Atom.truth_holds.mpr
  cases h with
  | iteTrue ha hb => cases right <;> simpa
  | iteFalse _ hf => cases hf

-- a value of a datatype with one constructor is made with it, so each of its fields is there
theorem rule_fieldDefined (hP : P.wellTyped = true) (hI : I.WellTyped P) {vars : List (Nat × Ty)} {ρ : Env}
    (hρ : Env.wellSorted P ρ vars) {s : Term} {D i : Nat} {fields : List Ty} {ty : Ty}
    (hs : ∃ v, Eval P I ρ [] s v) (ht : typeOf P (paramCtx vars) [] s = some (.data D))
    (hone : (P.datatypes[D]?).map (·.ctors.length) = some 1) (hct : P.ctorFields? D 0 = some fields)
    (hf : fields[i]? = some ty) :
    ∃ v, Eval P I ρ [] (.match ty s [.field 0 i ty]) v := by
  obtain ⟨v, hv⟩ := hs
  have htyped := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil ht
  match v, htyped with
  | .bool _, htyped => simp [Value.hasTy] at htyped
  | .int _, htyped => simp [Value.hasTy] at htyped
  | .data c vs, htyped =>
    simp only [Value.hasTy] at htyped
    split at htyped
    · rename_i tys htys
      have hc : c = 0 := by
        cases hD : P.datatypes[D]? with
        | none => simp [hD] at hone
        | some Dt =>
          have h1 : Dt.ctors.length = 1 := by simpa [hD] using hone
          have := ctor_lt_of_ctorFields hD htys
          omega
      subst hc
      have htf : tys = fields := by
        rw [htys] at hct
        exact Option.some.inj hct
      subst htf
      have hlen := Value.allHaveTy_length htyped
      obtain ⟨w, hw⟩ : ∃ w, vs[i]? = some w := by
        cases h : vs[i]? with
        | some w => exact ⟨w, rfl⟩
        | none =>
          have hge := List.getElem?_eq_none_iff.mp h
          have hnone : tys[i]? = none := List.getElem?_eq_none_iff.mpr (by omega)
          rw [hnone] at hf
          cases hf
      exact ⟨w, .matchArm hv rfl (.field rfl hw)⟩
    · cases htyped

-- a value of the subject's datatype is made with one of its constructors, and that constructor's
-- arm, reading no field, has the value it has at the top
theorem rule_matchDefined (hP : P.wellTyped = true) (hI : I.WellTyped P) {vars : List (Nat × Ty)} {ρ : Env}
    (hρ : Env.wellSorted P ρ vars) {s : Term} {D : Nat} {ty : Ty} {arms : List Term}
    (hs : ∃ v, Eval P I ρ [] s v) (ht : typeOf P (paramCtx vars) [] s = some (.data D))
    (hn : (P.datatypes[D]?).map (·.ctors.length) = some arms.length)
    (hsc : Term.scopedList 0 arms = true) (harms : ∀ a ∈ arms, ∃ v, Eval P I ρ [] a v) :
    ∃ v, Eval P I ρ [] (.match ty s arms) v := by
  obtain ⟨v, hv⟩ := hs
  have htyped := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil ht
  match v, htyped with
  | .bool _, htyped => simp [Value.hasTy] at htyped
  | .int _, htyped => simp [Value.hasTy] at htyped
  | .data c vs, htyped =>
    simp only [Value.hasTy] at htyped
    split at htyped
    · rename_i tys htys
      have hlt : c < arms.length := by
        cases hD : P.datatypes[D]? with
        | none => simp [hD] at hn
        | some Dt =>
          have hlen : Dt.ctors.length = arms.length := by simpa [hD] using hn
          have := ctor_lt_of_ctorFields hD htys
          omega
      have hmem : arms[c] ∈ arms := List.getElem_mem hlt
      obtain ⟨w, hw⟩ := harms _ hmem
      have hscoped := (Term.scopedList_iff.mp hsc) _ hmem
      exact ⟨w, .matchArm hv (List.getElem?_eq_getElem hlt) (Eval.closed hscoped hw)⟩
    · cases htyped

theorem rule_strict {t s : Term} {i : Nat} {ρ : Env} (hs : t.strictArg i = some s)
    (h : (Atom.defined t).holds P I ρ) : (Atom.defined s).holds P I ρ := by
  obtain ⟨w, hw⟩ := h
  have of_list : ∀ {args : List Term} {vs : List Value}, EvalList P I ρ [] args vs → args[i]? = some s →
      ∃ v, Eval P I ρ [] s v := by
    intro args vs hvs ha
    have hi := (List.getElem?_eq_some_iff.mp ha).1
    have hl := EvalList.length hvs
    exact ⟨vs[i]'(by omega), EvalList.get hvs ha (List.getElem?_eq_getElem _)⟩
  cases t <;> simp only [Term.strictArg] at hs
  all_goals (try cases hs)
  case ctor => cases hw with | ctor hvs => exact of_list hvs hs
  case app =>
    cases hw with
    | app _ _ hvs _ _ => exact of_list hvs hs
    | opaqueApp _ _ hvs => exact of_list hvs hs
  case «match» =>
    split at hs
    · cases hs; cases hw with | matchArm hsub _ _ => exact ⟨_, hsub⟩
    · cases hs
  case ite =>
    split at hs
    · cases hs
      cases hw with
      | iteTrue hc _ => exact ⟨_, hc⟩
      | iteFalse hc _ => exact ⟨_, hc⟩
    · cases hs
  case un =>
    split at hs
    · cases hs; cases hw with | un ha _ => exact ⟨_, ha⟩
    · cases hs
  case bin =>
    split at hs
    · cases hs; cases hw with | bin ha _ _ => exact ⟨_, ha⟩
    · split at hs
      · cases hs; cases hw with | bin _ hb _ => exact ⟨_, hb⟩
      · cases hs

theorem rule_leaf {t : Term} {ρ : Env} (h : t.isLeaf = true) : (Atom.defined t).holds P I ρ := by
  cases t <;> simp [Term.isLeaf] at h
  · exact ⟨_, .var⟩
  · exact ⟨_, .int⟩
  · exact ⟨_, .bool⟩

-- what a guard the kernel built says about the operand's value
theorem hasTy_int {v : Value} {w : Nat} {s : Bool} (h : Value.hasTy P v (.int w s) = true) :
    ∃ n, v = .int n ∧ n < 2 ^ w := by
  cases v <;> simp [Value.hasTy] at h
  exact ⟨_, rfl, h⟩

theorem eval_notEq {ρ : Env} {aty : Ty} {b : Term} {n y : Nat} (hb : Eval P I ρ [] b (.int y))
    (h : Eval P I ρ [] (notEq aty b n) (.bool true)) : y ≠ n % 2 ^ aty.width := by
  simp only [notEq] at h
  cases h with
  | un hinner happ =>
    cases hinner with
    | bin hb' hn happ2 =>
      cases Eval.det hb' hb
      cases hn
      simp [applyBin] at happ2
      subst happ2
      simp [applyUn] at happ
      exact happ

theorem eval_count {ρ : Env} {w : Nat} {b : Term} {y : Nat} (hb : Eval P I ρ [] b (.int y))
    (h : Eval P I ρ [] (.bin .lt .bool (.int w false) b (.int (.int w false) w)) (.bool true)) :
    y % 2 ^ w < w := by
  cases h with
  | bin hb' hn happ =>
    cases Eval.det hb' hb
    cases hn
    simp [applyBin, Bits.lt, Bits.bv, Ty.width, Ty.signed, BitVec.ult] at happ
    exact happ

theorem signed_count {w y : Nat} (hy : y < 2 ^ w)
    (hle : Bits.le true w 0 y = true) (hlt : Bits.lt true w y w = true) : y % 2 ^ w < w := by
  rw [Nat.mod_eq_of_lt hy]
  have hw : w < 2 ^ w := Nat.lt_two_pow_self
  simp only [Bits.le, Bits.lt, Bits.bv, ite_true] at hle hlt
  rw [BitVec.sle_iff_toInt_le] at hle
  rw [BitVec.slt_iff_toInt_lt] at hlt
  simp only [BitVec.toInt_eq_toNat_cond, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hy, Nat.mod_eq_of_lt hw,
    Nat.zero_mod] at hle hlt
  split at hlt <;> split at hlt <;> split at hle <;> omega

-- a signed count is defined between zero and the width
theorem eval_count_signed {ρ : Env} {w : Nat} {b : Term} {y : Nat} (hy : y < 2 ^ w)
    (hb : Eval P I ρ [] b (.int y))
    (h0 : Eval P I ρ [] (.bin .le .bool (.int w true) (.int (.int w true) 0) b) (.bool true))
    (h : Eval P I ρ [] (.bin .lt .bool (.int w true) b (.int (.int w true) w)) (.bool true)) :
    y % 2 ^ w < w := by
  cases h with
  | bin hb' hn happ =>
    cases Eval.det hb' hb
    cases hn
    cases h0 with
    | bin hz hb'' happ0 =>
      cases Eval.det hb'' hb
      cases hz
      simp [applyBin, Ty.width, Ty.signed] at happ happ0
      exact signed_count hy happ0 happ

theorem divDefined_of_guards {ρ : Env} {w : Nat} {s : Bool} {a b : Term} {x y : Nat} (hy : y < 2 ^ w)
    (hx : x < 2 ^ w) (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (g1 : Eval P I ρ [] (notEq (.int w s) b 0) (.bool true))
    (g2 : s = true → Eval P I ρ [] (lowestOverMinusOne (.int w s) a b) (.bool true)) :
    Bits.divDefined s w x y = true := by
  have h1 := eval_notEq hb g1
  simp only [Ty.width, Nat.zero_mod] at h1
  simp only [Bits.divDefined, Nat.mod_eq_of_lt hy, Nat.mod_eq_of_lt hx]
  cases s with
  | false => simp [h1]
  | true =>
    have g := g2 rfl
    simp only [lowestOverMinusOne] at g
    cases g with
    | iteTrue _ hn =>
      have h2 := eval_notEq hb hn
      simp only [Ty.width] at h2
      rw [Nat.mod_eq_of_lt (by omega)] at h2
      simp [Bits.allOnes, h1, h2]
    | iteFalse hc _ =>
      cases hc with
      | bin ha' hl happ =>
        cases Eval.det ha' ha
        cases hl
        simp only [applyBin, Ty.width, Option.some.injEq, Value.bool.injEq, beq_eq_false_iff_ne] at happ
        by_cases hw : w > 0
        · have hlow : 2 ^ (w - 1) % 2 ^ w = 2 ^ (w - 1) :=
            Nat.mod_eq_of_lt (Nat.pow_lt_pow_right (by omega) (by omega))
          rw [hlow] at happ
          simp [h1, Bits.lowest, happ]
        · simp [h1, hw]

theorem rule_opDefined {vars : List (Nat × Ty)} {t : Term} {τ : Ty} {gs : List Term} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    (hty : typeOf P (paramCtx vars) [] t = some τ) (hgs : t.opGuards = some gs)
    (hdefs : ∀ a ∈ t.operands, ∃ v, Eval P I ρ [] a v)
    (hguards : ∀ g ∈ gs, (Atom.truth g).holds P I ρ) : (Atom.defined t).holds P I ρ := by
  have hΓ := Env.typed_of_wellSorted hρ
  have guard : ∀ g ∈ gs, Eval P I ρ [] g (.bool true) := fun g hg => Atom.truth_holds.mp (hguards g hg)
  cases t
  case bin op ty aty a b =>
    simp only [typeOf] at hty
    split at hty
    · rename_i hcond
      obtain ⟨hta, htb, hok⟩ := hcond
      obtain ⟨va, hva⟩ := hdefs a (by simp [Term.operands])
      obtain ⟨vb, hvb⟩ := hdefs b (by simp [Term.operands])
      have tva := Eval.typed hP hI hva hΓ Stack.typed_nil hta
      have tvb := Eval.typed hP hI hvb hΓ Stack.typed_nil htb
      have key : ∃ v, applyBin op ty aty va vb = some v := by
        cases op <;> cases ty <;> cases aty <;> simp only [binTyOk] at hok <;> (try simp at hok)
        all_goals first
          | (cases va <;> cases vb <;> simp [applyBin]; done)
          | skip
        all_goals (obtain ⟨x, rfl, hx⟩ := hasTy_int tva; obtain ⟨y, rfl, hy⟩ := hasTy_int tvb)
        all_goals (try (simp [applyBin]; done))
        all_goals (obtain ⟨rfl, rfl⟩ := hok)
        all_goals (rename_i w s; cases s <;> simp only [Term.opGuards, Ty.signed] at hgs <;>
          simp at hgs <;> subst hgs)
        all_goals first
          | (have hd := divDefined_of_guards hy hx hva hvb (guard _ (List.mem_cons_self ..))
                (fun h => by cases h <;> exact guard _ (List.mem_cons_of_mem _ (List.mem_cons_self ..)))
             exact Option.isSome_iff_exists.mp (by simp [applyBin, partialOp, Ty.width, Ty.signed, hd]))
          | (have hd : Bits.shiftDefined w y = true := by
                simp only [Bits.shiftDefined, decide_eq_true_eq]
                exact eval_count hvb (guard _ (List.mem_cons_self ..))
             exact Option.isSome_iff_exists.mp (by simp [applyBin, partialOp, Ty.width, Ty.signed, hd]))
          | (have hd : Bits.shiftDefined w y = true := by
                simp only [Bits.shiftDefined, decide_eq_true_eq]
                exact eval_count_signed hy hvb (guard _ (List.mem_cons_self ..))
                  (guard _ (List.mem_cons_of_mem _ (List.mem_cons_self ..)))
             exact Option.isSome_iff_exists.mp (by simp [applyBin, partialOp, Ty.width, Ty.signed, hd]))
      obtain ⟨v, hv⟩ := key
      exact ⟨v, .bin hva hvb hv⟩
    · cases hty
  case un op ty aty a =>
    simp only [typeOf] at hty
    split at hty
    · rename_i hcond
      obtain ⟨hta, hok⟩ := hcond
      obtain ⟨va, hva⟩ := hdefs a (by simp [Term.operands])
      have tva := Eval.typed hP hI hva hΓ Stack.typed_nil hta
      have key : ∃ v, applyUn op ty aty va = some v := by
        cases op <;> cases ty <;> cases aty <;> simp only [unTyOk] at hok <;> (try simp at hok)
        all_goals first
          | (obtain ⟨x, rfl, _⟩ := hasTy_int tva; simp [applyUn])
          | (cases va <;> simp [Value.hasTy] at tva; simp [applyUn])
      obtain ⟨v, hv⟩ := key
      exact ⟨v, .un hva hv⟩
    · cases hty
  all_goals simp [Term.opGuards] at hgs

theorem rule_remBelow {ρ : Env} {ty : Ty} {a b : Term}
    (hd : (Atom.defined (.bin .rem ty ty a b)).holds P I ρ)
    (hpos : (Atom.truth (.bin .lt .bool ty (.int ty 0) b)).holds P I ρ) :
    (Atom.truth (.bin .lt .bool ty (.bin .rem ty ty a b) b)).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv⟩ := hd
  have hp := Atom.truth_holds.mp hpos
  cases hv with
  | bin hva hvb happ =>
    cases hp with
    | bin h0 hvb' hlt =>
      cases Eval.det hvb' hvb
      cases h0
      refine .bin (.bin hva hvb happ) hvb ?_
      rename_i va vb
      cases va <;> cases vb
      all_goals try (simp [applyBin] at happ; done)
      rename_i x y
      simp only [applyBin] at happ hlt
      obtain rfl := partialOp_some happ
      simp only [applyBin, Option.some.injEq, Value.bool.injEq, Nat.zero_mod] at hlt ⊢
      cases hs : ty.signed
      · simp only [Bits.lt, Bits.rem, Bits.bv, hs, Bool.false_eq_true, ite_false, BitVec.ofNat_toNat,
          BitVec.setWidth_eq] at hlt ⊢
        rw [BitVec.ult_iff_lt] at hlt ⊢
        exact BitVec.umod_lt _ hlt
      · simp only [Bits.lt, Bits.rem, Bits.bv, hs, ite_true, BitVec.ofNat_toNat, BitVec.setWidth_eq] at hlt ⊢
        rw [BitVec.slt_iff_toInt_lt] at hlt ⊢
        rw [BitVec.toInt_srem]
        simp at hlt
        exact Int.tmod_lt_of_pos _ hlt

-- an unsigned division, as natural numbers: nothing wraps below the top
theorem divParts_values {w x c : Nat} (hx : x < 2 ^ w) (hc : c < 2 ^ w) :
    Bits.div false w x c = x / c ∧ Bits.rem false w x c = x % c ∧
      Bits.mul w c (x / c) = c * (x / c) ∧ Bits.sub w x (c * (x / c)) = x % c := by
  have hm : c * (x / c) ≤ x := Nat.mul_div_le x c
  have hmw : c * (x / c) < 2 ^ w := Nat.lt_of_le_of_lt hm hx
  have hqw : x / c < 2 ^ w := Nat.lt_of_le_of_lt (Nat.div_le_self x c) hx
  have hsplit : c * (x / c) + x % c = x := Nat.div_add_mod x c
  refine ⟨?_, ?_, ?_, ?_⟩
  · simp only [Bits.div, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_udiv, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hc]
  · simp only [Bits.rem, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_umod, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hc]
  · simp only [Bits.mul, Bits.bv, BitVec.toNat_mul, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hc,
      Nat.mod_eq_of_lt hqw, Nat.mod_eq_of_lt hmw]
  · simp only [Bits.sub, Bits.bv, BitVec.toNat_sub, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hx,
      Nat.mod_eq_of_lt hmw]
    have : 2 ^ w - c * (x / c) + x = 2 ^ w + x % c := by omega
    rw [this, Nat.add_mod_left, Nat.mod_eq_of_lt (Nat.lt_of_le_of_lt (Nat.mod_le x c) hx)]

-- each fact `divFacts` names holds wherever `a` has a value
theorem rule_divParts {vars : List (Nat × Ty)} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    {a : Term} {w c k : Nat} {fact : Term}
    (hty : typeOf P (paramCtx vars) [] a = some (.int w false)) (hc0 : c % 2 ^ w ≠ 0)
    (hd : (Atom.defined a).holds P I ρ) (hk : (divFacts a (.int w false) c)[k]? = some fact) :
    (Atom.truth fact).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv⟩ := hd
  have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  cases v with
  | bool _ => simp [Value.hasTy] at tv
  | data _ _ => simp [Value.hasTy] at tv
  | int x =>
  simp only [Value.hasTy, decide_eq_true_eq] at tv
  have hcw : c % 2 ^ w < 2 ^ w := Nat.mod_lt _ (Nat.two_pow_pos w)
  obtain ⟨hdiv, hrem, hmul, hsub⟩ := divParts_values tv hcw
  have hlit : Eval P I ρ [] (.int (.int w false) c) (.int (c % 2 ^ w)) := .int
  have hdefd : Bits.divDefined false w x (c % 2 ^ w) = true := by
    simp [Bits.divDefined, Nat.mod_eq_of_lt hcw, hc0]
  have hq : Eval P I ρ [] (.bin .div (.int w false) (.int w false) a (.int (.int w false) c)) (.int (x / (c % 2 ^ w))) :=
    .bin hv hlit (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hdiv])
  have hr : Eval P I ρ [] (.bin .rem (.int w false) (.int w false) a (.int (.int w false) c)) (.int (x % (c % 2 ^ w))) :=
    .bin hv hlit (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hrem])
  have hm : Eval P I ρ [] (.bin .mul (.int w false) (.int w false) (.int (.int w false) c)
      (.bin .div (.int w false) (.int w false) a (.int (.int w false) c))) (.int ((c % 2 ^ w) * (x / (c % 2 ^ w)))) :=
    .bin hlit hq (by simp only [applyBin, Ty.width, hmul])
  have hle := Nat.mul_div_le x (c % 2 ^ w)
  have hmw : (c % 2 ^ w) * (x / (c % 2 ^ w)) < 2 ^ w := Nat.lt_of_le_of_lt hle tv
  have hqw : x / (c % 2 ^ w) < 2 ^ w := Nat.lt_of_le_of_lt (Nat.div_le_self _ _) tv
  have hrw : x % (c % 2 ^ w) < c % 2 ^ w := Nat.mod_lt _ (Nat.pos_of_ne_zero hc0)
  match k, hk with
  | 0, hk =>
    simp only [divFacts, List.getElem?_cons_zero, Option.some.injEq] at hk
    subst hk
    refine .bin hq .int ?_
    have htop : (2 ^ w - 1) / (c % 2 ^ w) < 2 ^ w := Nat.lt_of_le_of_lt (Nat.div_le_self _ _) (by omega)
    simp only [applyBin, Ty.width, Ty.signed, Bits.le, Bits.bv, Bool.false_eq_true, ite_false,
      Option.some.injEq, Value.bool.injEq, BitVec.ule, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hqw,
      Nat.mod_eq_of_lt htop, decide_eq_true_eq]
    exact Nat.div_le_div_right (by omega)
  | 1, hk =>
    simp only [divFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
    subst hk
    refine .bin hm hv ?_
    simp only [applyBin, Ty.width, Ty.signed, Bits.le, Bits.bv, Bool.false_eq_true, ite_false,
      Option.some.injEq, Value.bool.injEq, BitVec.ule, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hmw,
      Nat.mod_eq_of_lt tv, decide_eq_true_eq]
    exact hle
  | 2, hk =>
    simp only [divFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
    subst hk
    have hs : Eval P I ρ [] (.bin .sub (.int w false) (.int w false) a (.bin .mul (.int w false) (.int w false)
        (.int (.int w false) c) (.bin .div (.int w false) (.int w false) a (.int (.int w false) c))))
        (.int (x % (c % 2 ^ w))) :=
      .bin hv hm (by simp only [applyBin, Ty.width, hsub])
    refine .bin hs hr ?_
    simp [applyBin]
  | 3, hk =>
    simp only [divFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
    subst hk
    refine .bin hr hlit ?_
    simp only [applyBin, Ty.width, Ty.signed, Bits.lt, Bits.bv, Bool.false_eq_true, ite_false,
      Option.some.injEq, Value.bool.injEq, BitVec.ult, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt (Nat.lt_trans hrw hcw), Nat.mod_eq_of_lt hcw, decide_eq_true_eq]
    exact hrw
  | n + 4, hk => simp [divFacts] at hk

/- a signed division by a positive literal -/

-- truncation, as integers: the parts recombine, the remainder lies strictly inside `c` and takes
-- the dividend's sign, as the quotient does
theorem tdiv_parts {X C : Int} (hC : 0 < C) :
    C * X.tdiv C + X.tmod C = X ∧ -C < X.tmod C ∧ X.tmod C < C ∧
      (0 ≤ X → 0 ≤ X.tdiv C ∧ 0 ≤ X.tmod C) ∧ (X < 0 → X.tdiv C ≤ 0 ∧ X.tmod C ≤ 0) := by
  have e := Int.tmod_def X C
  refine ⟨by omega, Int.lt_tmod_of_pos X hC, Int.tmod_lt_of_pos X hC,
    fun h => ⟨Int.tdiv_nonneg h (by omega), Int.tmod_nonneg C h⟩, fun h => ?_⟩
  have h1 := Int.tdiv_nonneg (a := -X) (b := C) (by omega) (by omega)
  have h2 := Int.tmod_nonneg (a := -X) C (by omega)
  rw [Int.neg_tdiv] at h1
  rw [Int.neg_tmod] at h2
  omega

-- a quotient bounded by a natural number's share of `c`
theorem le_natDiv {q : Int} {c n : Nat} (hc : 0 < c) (h : (c : Int) * q ≤ n) : q ≤ ((n / c : Nat) : Int) := by
  rcases Int.lt_or_le q 0 with hq | hq
  · have := Int.natCast_nonneg (n / c); omega
  · obtain ⟨k, rfl⟩ := Int.eq_ofNat_of_zero_le hq
    have hk : c * k ≤ n := by exact_mod_cast h
    have := (Nat.le_div_iff_mul_le hc).mpr (by rw [Nat.mul_comm]; exact hk)
    exact_mod_cast this

-- a pattern below the sign bit reads as itself, and one `k` below the top as `-k`
theorem sread_low {w n : Nat} (h : 2 * n < 2 ^ w) : sread w n = n := by
  simp [sread, h]

theorem sread_negLit {w k : Nat} (hk0 : 0 < k) (hk : 2 * k ≤ 2 ^ w) :
    sread w ((2 ^ w - k) % 2 ^ w) = -(k : Int) := by
  have hlt : 2 ^ w - k < 2 ^ w := by omega
  rw [Nat.mod_eq_of_lt hlt]
  simp only [sread, show ¬(2 * (2 ^ w - k) < 2 ^ w) by omega, ite_false]
  omega

-- a signed division by a positive literal, as `BitVec` truncates it
theorem sdiv_values {w x c : Nat} (hw : 0 < w) (hx : x < 2 ^ w) (hc0 : 0 < c) (hc : 2 * c < 2 ^ w) :
    sread w (Bits.div true w x c) = (sread w x).tdiv c ∧ sread w (Bits.rem true w x c) = (sread w x).tmod c := by
  have hcw : c < 2 ^ w := by omega
  have hne : Bits.bv w c ≠ -1#w := by
    intro h
    have := congrArg BitVec.toNat h
    simp only [Bits.bv, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hcw, BitVec.toNat_neg, BitVec.toNat_ofNat] at this
    have h2 : 2 ≤ 2 ^ w := by
      have := Nat.pow_le_pow_right (show 0 < 2 by decide) hw; simpa using this
    have h1 : 1 % 2 ^ w = 1 := Nat.mod_eq_of_lt (by omega)
    rw [h1, Nat.mod_eq_of_lt (by omega)] at this
    omega
  constructor
  · simp only [Bits.div, ite_true]
    rw [← toInt_eq_sread, BitVec.toInt_sdiv_of_ne_or_ne _ _ (Or.inr hne), toInt_bv hx, toInt_bv hcw, sread_low hc]
  · simp only [Bits.rem, ite_true]
    rw [← toInt_eq_sread, BitVec.toInt_srem, toInt_bv hx, toInt_bv hcw, sread_low hc]

-- a signed comparison whose sides read as integers that compare so
theorem sle_true {stk : Stack} {ρ : Env} {w lb rb : Nat} {L R : Term} (hL : Eval P I ρ stk L (.int lb))
    (hR : Eval P I ρ stk R (.int rb)) (hlb : lb < 2 ^ w) (hrb : rb < 2 ^ w) (h : sread w lb ≤ sread w rb) :
    Eval P I ρ stk (.bin .le .bool (.int w true) L R) (.bool true) :=
  .bin hL hR (by simp only [applyBin, Ty.width, Ty.signed, bits_le_read true hlb hrb, readAt, ite_true,
    decide_eq_true h])

theorem slt_true {stk : Stack} {ρ : Env} {w lb rb : Nat} {L R : Term} (hL : Eval P I ρ stk L (.int lb))
    (hR : Eval P I ρ stk R (.int rb)) (hlb : lb < 2 ^ w) (hrb : rb < 2 ^ w) (h : sread w lb < sread w rb) :
    Eval P I ρ stk (.bin .lt .bool (.int w true) L R) (.bool true) :=
  .bin hL hR (by simp only [applyBin, Ty.width, Ty.signed, bits_lt_read true hlb hrb, readAt, ite_true,
    decide_eq_true h])

theorem seq_true {stk : Stack} {ρ : Env} {w lb rb : Nat} {L R : Term} (hL : Eval P I ρ stk L (.int lb))
    (hR : Eval P I ρ stk R (.int rb)) (hlb : lb < 2 ^ w) (hrb : rb < 2 ^ w) (h : sread w lb = sread w rb) :
    Eval P I ρ stk (.bin .eq .bool (.int w true) L R) (.bool true) := by
  have e := readAt_inj (s := true) hlb hrb (by simpa [readAt] using h)
  subst e
  exact .bin hL hR (by simp [applyBin])

-- what `DivKnown.of` read off the dividend: a value, and its sign where that was the atom
theorem divKnown_value {ρ : Env} {a : Term} {w : Nat} {got : Atom} {known : DivKnown}
    (hk : DivKnown.of a (.int w true) got = some known) (hg : got.holds P I ρ) :
    ∃ v, Eval P I ρ [] a v ∧ (known = .nonneg → ∀ x, v = .int x → x < 2 ^ w → 0 ≤ sread w x) ∧
      (known = .neg → ∀ x, v = .int x → x < 2 ^ w → sread w x < 0) := by
  unfold DivKnown.of at hk
  split at hk
  · rename_i hb
    cases hk
    rw [Atom.eq_of_beq hb] at hg
    obtain ⟨v, hv⟩ := hg
    exact ⟨v, hv, by simp, by simp⟩
  · split at hk
    · rename_i _ hb
      cases hk
      rw [Atom.eq_of_beq hb] at hg
      have ht := Atom.truth_holds.mp hg
      cases ht with
      | bin h0 hva happ =>
      cases h0
      refine ⟨_, hva, fun _ x hx hxw => ?_, by simp⟩
      subst hx
      have h0w : 0 < 2 ^ w := two_pow_pos w
      simp only [applyBin, Ty.width, Ty.signed, Nat.zero_mod, Option.some.injEq, Value.bool.injEq] at happ
      rw [bits_le_read true h0w hxw] at happ
      simp only [readAt, ite_true, decide_eq_true_eq] at happ
      rw [show sread w 0 = 0 from sread_low (by omega)] at happ
      exact happ
    · split at hk
      · rename_i _ _ hb
        cases hk
        rw [Atom.eq_of_beq hb] at hg
        have ht := Atom.truth_holds.mp hg
        cases ht with
        | bin hva h0 happ =>
        cases h0
        refine ⟨_, hva, by simp, fun _ x hx hxw => ?_⟩
        subst hx
        have h0w : 0 < 2 ^ w := two_pow_pos w
        simp only [applyBin, Ty.width, Ty.signed, Nat.zero_mod, Option.some.injEq, Value.bool.injEq] at happ
        rw [bits_lt_read true hxw h0w] at happ
        simp only [readAt, ite_true, decide_eq_true_eq] at happ
        rw [show sread w 0 = 0 from sread_low (by omega)] at happ
        exact happ
      · cases hk

-- each fact `sdivFacts` names holds wherever what it is keyed on does
theorem rule_sdivParts {vars : List (Nat × Ty)} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    {a : Term} {w c k : Nat} {got : Atom} {known : DivKnown} {fact : Term}
    (hty : typeOf P (paramCtx vars) [] a = some (.int w true)) (hc : positiveLit w c = true)
    (hkn : DivKnown.of a (.int w true) got = some known) (hg : got.holds P I ρ)
    (hk : (sdivFacts a (.int w true) c known)[k]? = some fact) :
    (Atom.truth fact).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv, hnn, hng⟩ := divKnown_value hkn hg
  have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  cases v with
  | bool _ => simp [Value.hasTy] at tv
  | data _ _ => simp [Value.hasTy] at tv
  | int x =>
  simp only [Value.hasTy, decide_eq_true_eq] at tv
  simp only [positiveLit, Bool.and_eq_true, decide_eq_true_eq, bne_iff_ne, ne_eq] at hc
  obtain ⟨⟨hw, hc0⟩, hc2⟩ := hc
  -- the divisor as it reads, and the sort's halves
  generalize hcd : c % 2 ^ w = c' at hc0 hc2
  have hcw : c' < 2 ^ w := by omega
  have hH : 2 ^ (w - 1) + 2 ^ (w - 1) = 2 ^ w := Nat.two_pow_pred_add_two_pow_pred hw
  have hHpos : 0 < 2 ^ (w - 1) := two_pow_pos _
  obtain ⟨hdiv, hrem⟩ := sdiv_values hw tv (Nat.pos_of_ne_zero hc0) hc2
  generalize hX : sread w x = X at hdiv hrem
  have hXr := sread_range tv hw
  rw [hX] at hXr
  simp only [half] at hXr
  have hC : (0 : Int) < (c' : Int) := by exact_mod_cast Nat.pos_of_ne_zero hc0
  obtain ⟨hsum, hr0, hr1, hpos, hneg⟩ := tdiv_parts (X := X) hC
  have hlit : Eval P I ρ [] (.int (.int w true) c) (.int c') := by
    have h : Eval P I ρ [] (.int (.int w true) c) (.int (c % 2 ^ w)) := .int
    rwa [hcd] at h
  have hdefd : Bits.divDefined true w x c' = true := by
    have h2 : 2 ≤ 2 ^ w := by
      have := Nat.pow_le_pow_right (show 0 < 2 by decide) hw; simpa using this
    have hne1 : c' ≠ 2 ^ w - 1 := by omega
    simp [Bits.divDefined, Bits.allOnes, Nat.mod_eq_of_lt hcw, hc0, hne1]
  generalize hqb : Bits.div true w x c' = qb at hdiv
  generalize hrb : Bits.rem true w x c' = rb at hrem
  have hqw : qb < 2 ^ w := by rw [← hqb]; exact bits_lt _
  have hrw : rb < 2 ^ w := by rw [← hrb]; exact bits_lt _
  have hq : Eval P I ρ [] (.bin .div (.int w true) (.int w true) a (.int (.int w true) c)) (.int qb) :=
    .bin hv hlit (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hqb])
  have hr : Eval P I ρ [] (.bin .rem (.int w true) (.int w true) a (.int (.int w true) c)) (.int rb) :=
    .bin hv hlit (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hrb])
  have hzero : Eval P I ρ [] (.int (.int w true) 0) (.int 0) := by
    have h : Eval P I ρ [] (.int (.int w true) 0) (.int (0 % 2 ^ w)) := .int
    rwa [Nat.zero_mod] at h
  have hz : sread w 0 = 0 := sread_low (by omega)
  -- `c` times the quotient, and the dividend less it, read as integers where they lie in the sort
  have hm : Eval P I ρ [] (.bin .mul (.int w true) (.int w true) (.int (.int w true) c)
      (.bin .div (.int w true) (.int w true) a (.int (.int w true) c))) (.int (Bits.mul w c' qb)) :=
    .bin hlit hq (by simp only [applyBin, Ty.width])
  have hmw : Bits.mul w c' qb < 2 ^ w := bits_lt _
  have hmread : -(2 ^ (w - 1) : Nat) ≤ (c' : Int) * X.tdiv c' → (c' : Int) * X.tdiv c' ≤ (2 ^ (w - 1) : Nat) - 1 →
      sread w (Bits.mul w c' qb) = c' * X.tdiv c' := fun h0 h1 => by
    have e := readAt_eq_of_range (s := true) (n := Bits.mul w c' qb) (x := c' * X.tdiv c')
      ((bits_mul_cong w c' qb).trans ((Cong.refl _ _).mul (hdiv ▸ cong_sread w qb))) hmw (fun _ => hw)
      (by simp only [lowOf, half, ite_true]; omega) (by simp only [highOf, half, ite_true]; omega)
    simpa [readAt] using e
  have hs : Eval P I ρ [] (.bin .sub (.int w true) (.int w true) a (.bin .mul (.int w true) (.int w true)
      (.int (.int w true) c) (.bin .div (.int w true) (.int w true) a (.int (.int w true) c))))
      (.int (Bits.sub w x (Bits.mul w c' qb))) :=
    .bin hv hm (by simp only [applyBin, Ty.width])
  have hsw : Bits.sub w x (Bits.mul w c' qb) < 2 ^ w := bits_lt _
  have hsread : sread w (Bits.mul w c' qb) = c' * X.tdiv c' →
      sread w (Bits.sub w x (Bits.mul w c' qb)) = X.tmod c' := fun hmq => by
    have e := readAt_eq_of_range (s := true) (n := Bits.sub w x (Bits.mul w c' qb)) (x := X.tmod c')
      ((bits_sub_cong w x _).trans (by
        have h1 := hX ▸ cong_sread w x
        have h2 := hmq ▸ cong_sread w (Bits.mul w c' qb)
        have := h1.sub h2
        rwa [show X - c' * X.tdiv c' = X.tmod c' by omega] at this)) hsw (fun _ => hw)
      (by simp only [lowOf, half, ite_true]; omega) (by simp only [highOf, half, ite_true]; omega)
    simpa [readAt] using e
  cases known with
  | value =>
    match k, hk with
    | 0, hk =>
      simp only [sdivFacts, Ty.width, hcd, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      have hlw : (2 ^ (w - 1) - 1) / c' < 2 ^ w := by
        have := Nat.div_le_self (2 ^ (w - 1) - 1) c'; omega
      refine sle_true hq .int hqw (Nat.mod_lt _ (two_pow_pos _)) ?_
      simp only [Ty.width]
      rw [Nat.mod_eq_of_lt hlw, sread_low (n := (2 ^ (w - 1) - 1) / c') (by have := Nat.div_le_self (2 ^ (w - 1) - 1) c'; omega), hdiv]
      apply le_natDiv (Nat.pos_of_ne_zero hc0)
      rcases Int.lt_or_le X 0 with hx | hx
      · have := hneg hx
        have : (c' : Int) * X.tdiv c' ≤ 0 := Int.mul_nonpos_of_nonneg_of_nonpos (by omega) this.1
        omega
      · have := hpos hx; omega
    | 1, hk =>
      simp only [sdivFacts, Ty.width, hcd, List.getElem?_cons_succ, List.getElem?_cons_zero,
        Option.some.injEq, negLit] at hk
      subst hk
      have hk1 : 0 < 2 ^ (w - 1) / c' := Nat.div_pos (by omega) (Nat.pos_of_ne_zero hc0)
      have hk2 : 2 * (2 ^ (w - 1) / c') ≤ 2 ^ w := by have := Nat.div_le_self (2 ^ (w - 1)) c'; omega
      refine sle_true .int hq (Nat.mod_lt _ (two_pow_pos _)) hqw ?_
      simp only [Ty.width]
      rw [sread_negLit hk1 hk2, hdiv]
      have : -(X.tdiv c') ≤ ((2 ^ (w - 1) / c' : Nat) : Int) := by
        apply le_natDiv (Nat.pos_of_ne_zero hc0)
        rcases Int.lt_or_le X 0 with hx | hx
        · have := hneg hx; rw [Int.mul_neg]; omega
        · have := hpos hx
          have : 0 ≤ (c' : Int) * X.tdiv c' := Int.mul_nonneg (by omega) this.1
          rw [Int.mul_neg]; omega
      omega
    | 2, hk =>
      simp only [sdivFacts, Ty.width, hcd, List.getElem?_cons_succ, List.getElem?_cons_zero,
        Option.some.injEq] at hk
      subst hk
      refine slt_true hr hlit hrw hcw ?_
      rw [hrem, sread_low hc2]; exact hr1
    | 3, hk =>
      simp only [sdivFacts, Ty.width, hcd, List.getElem?_cons_succ, List.getElem?_cons_zero,
        Option.some.injEq, negLit] at hk
      subst hk
      refine slt_true .int hr (Nat.mod_lt _ (two_pow_pos _)) hrw ?_
      simp only [Ty.width]
      rw [sread_negLit (Nat.pos_of_ne_zero hc0) (by omega), hrem]; exact hr0
    | n + 4, hk => simp [sdivFacts] at hk
  | nonneg =>
    have hx := hnn rfl x rfl tv
    rw [hX] at hx
    obtain ⟨hq0, hr00⟩ := hpos hx
    have hcq0 : 0 ≤ (c' : Int) * X.tdiv c' := Int.mul_nonneg (by omega) hq0
    have hmq := hmread (by omega) (by omega)
    match k, hk with
    | 0, hk =>
      simp only [sdivFacts, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact sle_true hzero hq (two_pow_pos _) hqw (by rw [hz, hdiv]; exact hq0)
    | 1, hk =>
      simp only [sdivFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact sle_true hm hv hmw tv (by rw [hmq, hX]; omega)
    | 2, hk =>
      simp only [sdivFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact seq_true hs hr hsw hrw (by rw [hsread hmq, hrem])
    | n + 3, hk => simp [sdivFacts] at hk
  | neg =>
    have hx := hng rfl x rfl tv
    rw [hX] at hx
    obtain ⟨hq0, hr00⟩ := hneg hx
    have hcq0 : (c' : Int) * X.tdiv c' ≤ 0 := Int.mul_nonpos_of_nonneg_of_nonpos (by omega) hq0
    have hmq := hmread (by omega) (by omega)
    match k, hk with
    | 0, hk =>
      simp only [sdivFacts, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact sle_true hq hzero hqw (two_pow_pos _) (by rw [hz, hdiv]; exact hq0)
    | 1, hk =>
      simp only [sdivFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact sle_true hv hm tv hmw (by rw [hmq, hX]; omega)
    | 2, hk =>
      simp only [sdivFacts, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hk
      subst hk
      exact seq_true hs hr hsw hrw (by rw [hsread hmq, hrem])
    | n + 3, hk => simp [sdivFacts] at hk

-- an unsigned shift by a count below the width, as natural numbers
theorem shiftAs_values {w x K : Nat} (hx : x < 2 ^ w) (hK : K < w) :
    Bits.shr false w x K = x / 2 ^ K ∧ Bits.div false w x (2 ^ K) = x / 2 ^ K ∧
      Bits.shl w x K = Bits.mul w (2 ^ K) x := by
  have hKw : K < 2 ^ w := Nat.lt_trans hK Nat.lt_two_pow_self
  have hpw : 2 ^ K < 2 ^ w := Nat.pow_lt_pow_right (by decide) hK
  refine ⟨?_, ?_, ?_⟩
  · simp only [Bits.shr, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_ushiftRight, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hKw, Nat.shiftRight_eq_div_pow]
  · simp only [Bits.div, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_udiv, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hpw]
  · simp only [Bits.shl, Bits.mul, Bits.bv, BitVec.toNat_shiftLeft, BitVec.toNat_mul, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hKw, Nat.mod_eq_of_lt hpw, Nat.shiftLeft_eq, Nat.mul_comm]

-- an unsigned mask one below a power of two under the top, as natural numbers: a remainder
theorem maskAs_values {w x j : Nat} (hx : x < 2 ^ w) (hj : j < w) :
    Bits.bitAnd w x (2 ^ j - 1) = x % 2 ^ j ∧ Bits.bitAnd w (2 ^ j - 1) x = x % 2 ^ j ∧
      Bits.rem false w x (2 ^ j) = x % 2 ^ j := by
  have hpw : 2 ^ j < 2 ^ w := Nat.pow_lt_pow_right (by decide) hj
  have hmw : 2 ^ j - 1 < 2 ^ w := by omega
  refine ⟨?_, ?_, ?_⟩
  · simp only [Bits.bitAnd, Bits.bv, BitVec.toNat_and, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hx,
      Nat.mod_eq_of_lt hmw, Nat.and_two_pow_sub_one_eq_mod]
  · simp only [Bits.bitAnd, Bits.bv, BitVec.toNat_and, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hx,
      Nat.mod_eq_of_lt hmw, Nat.and_comm (2 ^ j - 1), Nat.and_two_pow_sub_one_eq_mod]
  · simp only [Bits.rem, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_umod, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt hx, Nat.mod_eq_of_lt hpw]

-- the mask `maskBelowTop` admits is `2^j - 1` for some j below the width
theorem maskBelowTop_spec {w m : Nat} (h : maskBelowTop w m = true) :
    ∃ j, j < w ∧ m % 2 ^ w = 2 ^ j - 1 ∧ m % 2 ^ w + 1 = 2 ^ j := by
  simp only [maskBelowTop, Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at h
  obtain ⟨hp, hj⟩ := h
  exact ⟨_, hj, by omega, hp.symm⟩

-- the equation `shiftFact` names holds wherever its operand has a value
theorem rule_shiftAs {vars : List (Nat × Ty)} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    {t a fact : Term} {ty : Ty} (hs : shiftFact t = some (a, ty, fact))
    (hty : typeOf P (paramCtx vars) [] a = some ty) (hd : (Atom.defined a).holds P I ρ) :
    (Atom.truth fact).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv⟩ := hd
  unfold shiftFact at hs
  split at hs
  · -- a' narrowed to ww bits, widened back
    rename_i ww vv a'
    split at hs
    · rename_i hwv
      simp only [Option.some.injEq, Prod.mk.injEq] at hs
      obtain ⟨rfl, rfl, rfl⟩ := hs
      have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
      cases v with
      | bool _ => simp [Value.hasTy] at tv
      | data _ _ => simp [Value.hasTy] at tv
      | int x =>
      simp only [Value.hasTy, decide_eq_true_eq] at tv
      obtain ⟨-, -, hrem⟩ := maskAs_values tv hwv
      have hpw : 2 ^ ww < 2 ^ vv := Nat.pow_lt_pow_right (by decide) hwv
      have hlow : x % 2 ^ ww < 2 ^ ww := Nat.mod_lt _ (Nat.two_pow_pos ww)
      have hn : Bits.cast false vv ww x = x % 2 ^ ww := by
        simp only [Bits.cast, Bits.bv, Bool.false_eq_true, ite_false, BitVec.toNat_setWidth,
          BitVec.toNat_ofNat, Nat.mod_eq_of_lt tv]
      have hin : Eval P I ρ [] (.un .cast (.int ww false) (.int vv false) a') (.int (x % 2 ^ ww)) :=
        .un hv (by simp only [applyUn, Ty.width, Ty.signed, hn])
      have hout : Eval P I ρ [] (.un .cast (.int vv false) (.int ww false) (.un .cast (.int ww false) (.int vv false) a'))
          (.int (x % 2 ^ ww)) :=
        .un hin (by simp only [applyUn, Ty.width, Ty.signed, cast_widen hlow (Nat.le_of_lt hwv)])
      have hp : Eval P I ρ [] (.int (.int vv false) (2 ^ ww)) (.int (2 ^ ww)) := by
        have h : Eval P I ρ [] (.int (.int vv false) (2 ^ ww)) (.int (2 ^ ww % 2 ^ vv)) := .int
        rwa [Nat.mod_eq_of_lt hpw] at h
      have hdefd : Bits.divDefined false vv x (2 ^ ww) = true := by
        simp [Bits.divDefined, Nat.mod_eq_of_lt hpw]
      have hr : Eval P I ρ [] (.bin .rem (.int vv false) (.int vv false) a' (.int (.int vv false) (2 ^ ww)))
          (.int (x % 2 ^ ww)) :=
        .bin hv hp (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hrem])
      exact .bin hout hr (by simp [applyBin])
    · cases hs
  · -- a' >> k
    rename_i w aty a' lty k
    split at hs
    · rename_i hc
      simp only [Option.some.injEq, Prod.mk.injEq] at hs
      obtain ⟨rfl, rfl, rfl⟩ := hs
      simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at hc
      have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
      cases v with
      | bool _ => simp [Value.hasTy] at tv
      | data _ _ => simp [Value.hasTy] at tv
      | int x =>
      simp only [Value.hasTy, decide_eq_true_eq] at tv
      have hK := hc.2
      obtain ⟨hshr, hdiv, -⟩ := shiftAs_values tv hK
      have hpw : 2 ^ (k % 2 ^ w) < 2 ^ w := Nat.pow_lt_pow_right (by decide) hK
      have hl : Eval P I ρ [] (.bin .shr (.int w false) (.int w false) a' (.int (.int w false) k)) (.int (x / 2 ^ (k % 2 ^ w))) :=
        .bin hv .int (by simp only [applyBin, Ty.width, Ty.signed, partialOp, Bits.shiftDefined, Nat.mod_mod, hK,
          decide_true, ite_true, hshr])
      have hp : Eval P I ρ [] (.int (.int w false) (2 ^ (k % 2 ^ w))) (.int (2 ^ (k % 2 ^ w))) := by
        have h : Eval P I ρ [] (.int (.int w false) (2 ^ (k % 2 ^ w))) (.int (2 ^ (k % 2 ^ w) % 2 ^ w)) := .int
        rwa [Nat.mod_eq_of_lt hpw] at h
      have hdefd : Bits.divDefined false w x (2 ^ (k % 2 ^ w)) = true := by
        simp [Bits.divDefined, Nat.mod_eq_of_lt hpw]
      have hr : Eval P I ρ [] (.bin .div (.int w false) (.int w false) a' (.int (.int w false) (2 ^ (k % 2 ^ w))))
          (.int (x / 2 ^ (k % 2 ^ w))) :=
        .bin hv hp (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hdiv])
      exact .bin hl hr (by simp [applyBin])
    · cases hs
  · -- a' << k
    rename_i w aty a' lty k
    split at hs
    · rename_i hc
      simp only [Option.some.injEq, Prod.mk.injEq] at hs
      obtain ⟨rfl, rfl, rfl⟩ := hs
      simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at hc
      have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
      cases v with
      | bool _ => simp [Value.hasTy] at tv
      | data _ _ => simp [Value.hasTy] at tv
      | int x =>
      simp only [Value.hasTy, decide_eq_true_eq] at tv
      have hK := hc.2
      obtain ⟨-, -, hshl⟩ := shiftAs_values tv hK
      have hpw : 2 ^ (k % 2 ^ w) < 2 ^ w := Nat.pow_lt_pow_right (by decide) hK
      have hl : Eval P I ρ [] (.bin .shl (.int w false) (.int w false) a' (.int (.int w false) k))
          (.int (Bits.mul w (2 ^ (k % 2 ^ w)) x)) :=
        .bin hv .int (by simp only [applyBin, Ty.width, partialOp, Bits.shiftDefined, Nat.mod_mod, hK,
          decide_true, ite_true, hshl])
      have hp : Eval P I ρ [] (.int (.int w false) (2 ^ (k % 2 ^ w))) (.int (2 ^ (k % 2 ^ w))) := by
        have h : Eval P I ρ [] (.int (.int w false) (2 ^ (k % 2 ^ w))) (.int (2 ^ (k % 2 ^ w) % 2 ^ w)) := .int
        rwa [Nat.mod_eq_of_lt hpw] at h
      have hr : Eval P I ρ [] (.bin .mul (.int w false) (.int w false) (.int (.int w false) (2 ^ (k % 2 ^ w))) a')
          (.int (Bits.mul w (2 ^ (k % 2 ^ w)) x)) :=
        .bin hp hv (by simp only [applyBin, Ty.width])
      exact .bin hl hr (by simp [applyBin])
    · cases hs
  · -- a' & m
    rename_i w aty a' lty m
    split at hs
    · rename_i hc
      simp only [Option.some.injEq, Prod.mk.injEq] at hs
      obtain ⟨rfl, rfl, rfl⟩ := hs
      simp only [Bool.and_eq_true, beq_iff_eq] at hc
      have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
      cases v with
      | bool _ => simp [Value.hasTy] at tv
      | data _ _ => simp [Value.hasTy] at tv
      | int x =>
      simp only [Value.hasTy, decide_eq_true_eq] at tv
      obtain ⟨j, hj, hm, hm1⟩ := maskBelowTop_spec hc.2
      obtain ⟨hand, -, hrem⟩ := maskAs_values tv hj
      have hpw : 2 ^ j < 2 ^ w := Nat.pow_lt_pow_right (by decide) hj
      have hl : Eval P I ρ [] (.bin .bitAnd (.int w false) (.int w false) a' (.int (.int w false) m)) (.int (x % 2 ^ j)) :=
        .bin hv .int (by simp only [applyBin, Ty.width, hm, hand])
      have hp : Eval P I ρ [] (.int (.int w false) (m % 2 ^ w + 1)) (.int (2 ^ j)) := by
        have h : Eval P I ρ [] (.int (.int w false) (m % 2 ^ w + 1)) (.int ((m % 2 ^ w + 1) % 2 ^ w)) := .int
        have e : (m % 2 ^ w + 1) % 2 ^ w = 2 ^ j := by rw [hm1, Nat.mod_eq_of_lt hpw]
        rwa [e] at h
      have hdefd : Bits.divDefined false w x (2 ^ j) = true := by
        simp [Bits.divDefined, Nat.mod_eq_of_lt hpw]
      have hr : Eval P I ρ [] (.bin .rem (.int w false) (.int w false) a' (.int (.int w false) (m % 2 ^ w + 1)))
          (.int (x % 2 ^ j)) :=
        .bin hv hp (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hrem])
      exact .bin hl hr (by simp [applyBin])
    · cases hs
  · -- m & a'
    rename_i w aty lty m a' _
    split at hs
    · rename_i hc
      simp only [Option.some.injEq, Prod.mk.injEq] at hs
      obtain ⟨rfl, rfl, rfl⟩ := hs
      simp only [Bool.and_eq_true, beq_iff_eq] at hc
      have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
      cases v with
      | bool _ => simp [Value.hasTy] at tv
      | data _ _ => simp [Value.hasTy] at tv
      | int x =>
      simp only [Value.hasTy, decide_eq_true_eq] at tv
      obtain ⟨j, hj, hm, hm1⟩ := maskBelowTop_spec hc.2
      obtain ⟨-, hand, hrem⟩ := maskAs_values tv hj
      have hpw : 2 ^ j < 2 ^ w := Nat.pow_lt_pow_right (by decide) hj
      have hl : Eval P I ρ [] (.bin .bitAnd (.int w false) (.int w false) (.int (.int w false) m) a') (.int (x % 2 ^ j)) :=
        .bin .int hv (by simp only [applyBin, Ty.width, hm, hand])
      have hp : Eval P I ρ [] (.int (.int w false) (m % 2 ^ w + 1)) (.int (2 ^ j)) := by
        have h : Eval P I ρ [] (.int (.int w false) (m % 2 ^ w + 1)) (.int ((m % 2 ^ w + 1) % 2 ^ w)) := .int
        have e : (m % 2 ^ w + 1) % 2 ^ w = 2 ^ j := by rw [hm1, Nat.mod_eq_of_lt hpw]
        rwa [e] at h
      have hdefd : Bits.divDefined false w x (2 ^ j) = true := by
        simp [Bits.divDefined, Nat.mod_eq_of_lt hpw]
      have hr : Eval P I ρ [] (.bin .rem (.int w false) (.int w false) a' (.int (.int w false) (m % 2 ^ w + 1)))
          (.int (x % 2 ^ j)) :=
        .bin hv hp (by simp only [applyBin, Ty.width, Ty.signed, partialOp, hdefd, ite_true, hrem])
      exact .bin hl hr (by simp [applyBin])
    · cases hs
  · cases hs

/- a signed shift right by a literal, and a zero divided -/

-- floor division by a positive `K`, of a dividend inside `K * J` either way
theorem floor_parts (X K J : Int) (hK : 0 < K) (hX0 : -(K * J) ≤ X) (hX1 : X < K * J) :
    -J ≤ X / K ∧ X / K ≤ J - 1 ∧ K * (X / K) ≤ X ∧ X ≤ K * (X / K) + (K - 1) ∧ -(K * J) ≤ K * (X / K) ∧ K * (X / K) ≤ K * J - K := by
  have hm0 := Int.emod_nonneg X (by omega : K ≠ 0)
  have hm1 := Int.emod_lt_of_pos X hK
  have hed := Int.emod_def X K
  have hlo : -J ≤ X / K := by
    have : K * (-J) < K * (X / K + 1) := by rw [Int.mul_neg, Int.mul_add]; omega
    have := Int.lt_of_mul_lt_mul_left this (by omega); omega
  have hhi : X / K ≤ J - 1 := by
    have : K * (X / K) < K * J := by omega
    have := Int.lt_of_mul_lt_mul_left this (by omega); omega
  refine ⟨hlo, hhi, by omega, by omega, ?_, ?_⟩
  · have := Int.mul_le_mul_of_nonneg_left hlo (by omega : 0 ≤ K); rw [Int.mul_neg] at this; exact this
  · have := Int.mul_le_mul_of_nonneg_left hhi (by omega : 0 ≤ K); rw [Int.mul_sub, Int.mul_one] at this; exact this


-- a signed shift right by a count below the sign bit, as integers: it rounds toward negative infinity
theorem sshr_values {w x k : Nat} (hx : x < 2 ^ w) (hk : k < w) :
    sread w (Bits.shr true w x k) = sread w x / ((2 ^ k : Nat) : Int) := by
  have hkw : k < 2 ^ w := Nat.lt_trans hk Nat.lt_two_pow_self
  simp only [Bits.shr, ite_true, Nat.mod_eq_of_lt hkw]
  rw [← toInt_eq_sread, BitVec.toInt_sshiftRight, toInt_bv hx, Int.shiftRight_eq_div_pow]

-- each fact `sshrFacts` names holds wherever its operand has a value
theorem rule_sshrParts {vars : List (Nat × Ty)} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    {a : Term} {w k j : Nat} {fact : Term}
    (hty : typeOf P (paramCtx vars) [] a = some (.int w true)) (hk : k + 1 < w)
    (hd : (Atom.defined a).holds P I ρ)
    (hj : (sshrFacts a (.int w true) k)[j]? = some fact) :
    (Atom.truth fact).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv⟩ := hd
  have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  cases v with
  | bool _ => simp [Value.hasTy] at tv
  | data _ _ => simp [Value.hasTy] at tv
  | int x =>
  simp only [Value.hasTy, decide_eq_true_eq] at tv
  have hw : 0 < w := by omega
  have hkw : k < 2 ^ w := Nat.lt_trans (by omega) Nat.lt_two_pow_self
  have hH : 2 ^ (w - 1) + 2 ^ (w - 1) = 2 ^ w := Nat.two_pow_pred_add_two_pow_pred hw
  have hsplit : 2 ^ (w - 1) = 2 ^ (w - 1 - k) * 2 ^ k := by
    rw [← Nat.pow_add]; congr 1; omega
  have hpk : 0 < 2 ^ k := two_pow_pos k
  have hpj : 0 < 2 ^ (w - 1 - k) := two_pow_pos _
  have hpk2 : 2 * 2 ^ k ≤ 2 ^ (w - 1) := by
    rw [hsplit]
    have : 2 ≤ 2 ^ (w - 1 - k) := by
      have := Nat.pow_le_pow_right (show 0 < 2 by decide) (show 1 ≤ w - 1 - k by omega); simpa using this
    exact Nat.mul_le_mul_right _ this
  have hpkw : 2 ^ k < 2 ^ w := by omega
  have hpjw : 2 ^ (w - 1 - k) ≤ 2 ^ (w - 1) := Nat.pow_le_pow_right (by decide) (by omega)
  generalize hX : sread w x = X
  have hXr := sread_range tv hw
  rw [hX] at hXr
  simp only [half] at hXr
  have hQ := sshr_values tv (by omega : k < w)
  rw [hX] at hQ
  generalize hqb : Bits.shr true w x k = qb at hQ
  have hqw : qb < 2 ^ w := by rw [← hqb]; exact bits_lt _
  have hJK : ((2 ^ (w - 1) : Nat) : Int) = ((2 ^ k : Nat) : Int) * ((2 ^ (w - 1 - k) : Nat) : Int) := by
    rw [hsplit, Nat.mul_comm]; push_cast; rfl
  obtain ⟨hQlo, hQhi, hQm, hQM, hQK, hQK'⟩ := floor_parts X ((2 ^ k : Nat) : Int) ((2 ^ (w - 1 - k) : Nat) : Int)
    (by exact_mod_cast hpk) (by omega) (by omega)
  have hshr : Eval P I ρ [] (.bin .shr (.int w true) (.int w true) a (.int (.int w true) k)) (.int qb) :=
    .bin hv .int (by simp only [applyBin, Ty.width, Ty.signed, partialOp, Bits.shiftDefined, Nat.mod_eq_of_lt hkw,
      show k < w by omega, decide_true, ite_true, hqb])
  have hplit : Eval P I ρ [] (.int (.int w true) (2 ^ k)) (.int (2 ^ k)) := by
    have h : Eval P I ρ [] (.int (.int w true) (2 ^ k)) (.int (2 ^ k % 2 ^ w)) := .int
    rwa [Nat.mod_eq_of_lt hpkw] at h
  have hpread : sread w (2 ^ k) = ((2 ^ k : Nat) : Int) := sread_low (by omega)
  have hm : Eval P I ρ [] (.bin .mul (.int w true) (.int w true) (.int (.int w true) (2 ^ k))
      (.bin .shr (.int w true) (.int w true) a (.int (.int w true) k))) (.int (Bits.mul w (2 ^ k) qb)) :=
    .bin hplit hshr (by simp only [applyBin, Ty.width])
  have hmw : Bits.mul w (2 ^ k) qb < 2 ^ w := bits_lt _
  have hmread : sread w (Bits.mul w (2 ^ k) qb) = ((2 ^ k : Nat) : Int) * (X / ((2 ^ k : Nat) : Int)) := by
    have e := readAt_eq_of_range (s := true) (n := Bits.mul w (2 ^ k) qb)
      (x := ((2 ^ k : Nat) : Int) * (X / ((2 ^ k : Nat) : Int)))
      ((bits_mul_cong w (2 ^ k) qb).trans ((Cong.refl _ _).mul (hQ ▸ cong_sread w qb))) hmw (fun _ => hw)
      (by simp only [lowOf, half, ite_true]; omega) (by simp only [highOf, half, ite_true]; omega)
    simpa [readAt] using e
  have hk1 : 2 ^ k - 1 < 2 ^ w := by omega
  have hk1c : ((2 ^ k - 1 : Nat) : Int) = ((2 ^ k : Nat) : Int) - 1 := by omega
  have hk1lit : Eval P I ρ [] (.int (.int w true) (2 ^ k - 1)) (.int (2 ^ k - 1)) := by
    have h : Eval P I ρ [] (.int (.int w true) (2 ^ k - 1)) (.int ((2 ^ k - 1) % 2 ^ w)) := .int
    rwa [Nat.mod_eq_of_lt hk1] at h
  match j, hj with
  | 0, hj =>
    simp only [sshrFacts, Ty.width, List.getElem?_cons_zero, Option.some.injEq] at hj
    subst hj
    have hl : 2 ^ (w - 1 - k) - 1 < 2 ^ w := by omega
    have hlit : Eval P I ρ [] (.int (.int w true) (2 ^ (w - 1 - k) - 1)) (.int (2 ^ (w - 1 - k) - 1)) := by
      have h : Eval P I ρ [] (.int (.int w true) (2 ^ (w - 1 - k) - 1)) (.int ((2 ^ (w - 1 - k) - 1) % 2 ^ w)) := .int
      rwa [Nat.mod_eq_of_lt hl] at h
    refine sle_true hshr hlit hqw hl ?_
    rw [hQ, sread_low (by omega)]
    have : ((2 ^ (w - 1 - k) - 1 : Nat) : Int) = ((2 ^ (w - 1 - k) : Nat) : Int) - 1 := by omega
    rw [this]; exact hQhi
  | 1, hj =>
    simp only [sshrFacts, Ty.width, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq, negLit] at hj
    subst hj
    refine sle_true .int hshr (Nat.mod_lt _ (two_pow_pos _)) hqw ?_
    simp only [Ty.width]
    rw [sread_negLit hpj (by omega), hQ]; exact hQlo
  | 2, hj =>
    simp only [sshrFacts, Ty.width, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hj
    subst hj
    refine sle_true hm hv hmw tv ?_
    rw [hmread, hX]; omega
  | 3, hj =>
    simp only [sshrFacts, Ty.width, List.getElem?_cons_succ, List.getElem?_cons_zero, Option.some.injEq] at hj
    subst hj
    have hs : Eval P I ρ [] (.bin .add (.int w true) (.int w true) (.bin .mul (.int w true) (.int w true)
        (.int (.int w true) (2 ^ k)) (.bin .shr (.int w true) (.int w true) a (.int (.int w true) k)))
        (.int (.int w true) (2 ^ k - 1))) (.int (Bits.add w (Bits.mul w (2 ^ k) qb) (2 ^ k - 1))) :=
      .bin hm hk1lit (by simp only [applyBin, Ty.width])
    have hsw : Bits.add w (Bits.mul w (2 ^ k) qb) (2 ^ k - 1) < 2 ^ w := bits_lt _
    have hsread : sread w (Bits.add w (Bits.mul w (2 ^ k) qb) (2 ^ k - 1)) =
        ((2 ^ k : Nat) : Int) * (X / ((2 ^ k : Nat) : Int)) + (((2 ^ k - 1 : Nat)) : Int) := by
      have e := readAt_eq_of_range (s := true) (n := Bits.add w (Bits.mul w (2 ^ k) qb) (2 ^ k - 1))
        (x := ((2 ^ k : Nat) : Int) * (X / ((2 ^ k : Nat) : Int)) + (((2 ^ k - 1 : Nat)) : Int))
        ((bits_add_cong w _ _).trans ((hmread ▸ cong_sread w (Bits.mul w (2 ^ k) qb)).add (Cong.refl _ _))) hsw (fun _ => hw)
        (by simp only [lowOf, half, ite_true]; omega) (by simp only [highOf, half, ite_true]; omega)
      simpa [readAt] using e
    refine sle_true hv hs tv hsw ?_
    rw [hsread, hX]; omega
  | n + 4, hj => simp [sshrFacts] at hj

-- zero over anything it is defined at
theorem zeroDiv_values (s : Bool) (w b : Nat) : Bits.div s w 0 b = 0 ∧ Bits.rem s w 0 b = 0 := by
  cases s <;> simp [Bits.div, Bits.rem, Bits.bv]

-- `0 / b` and `0 % b` are 0 wherever they have a value
theorem rule_zeroDiv {ρ : Env} {op : Op} {ty aty lty : Ty} {z : Nat} {b : Term}
    (hop : op = .div ∨ op = .rem) (hl : lty = ty) (hz : z % 2 ^ ty.width = 0)
    (hd : (Atom.defined (.bin op ty aty (.int lty z) b)).holds P I ρ) :
    (Atom.truth (.bin .eq .bool ty (.bin op ty aty (.int lty z) b) (.int ty 0))).holds P I ρ := by
  apply Atom.truth_holds.mpr
  obtain ⟨v, hv⟩ := hd
  subst hl
  have h0 : Eval P I ρ [] (.int lty 0) (.int 0) := by
    have h : Eval P I ρ [] (.int lty 0) (.int (0 % 2 ^ lty.width)) := .int
    rwa [Nat.zero_mod] at h
  cases hv with
  | bin hva hvb happ =>
    cases hva
    rw [hz] at happ
    refine .bin (.bin .int hvb (hz ▸ happ)) h0 ?_
    rename_i vb
    cases vb with
    | int y =>
      rcases hop with rfl | rfl <;> simp only [applyBin, partialOp] at happ <;> split at happ <;> cases happ <;>
        simp [applyBin, (zeroDiv_values _ _ _).1, (zeroDiv_values _ _ _).2]
    | bool _ => rcases hop with rfl | rfl <;> simp [applyBin] at happ
    | data _ _ => rcases hop with rfl | rfl <;> simp [applyBin] at happ

-- a boolean negated twice is itself
theorem rule_notNot {vars : List (Nat × Ty)} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars) {t : Term}
    (hty : typeOf P (paramCtx vars) [] t = some .bool) (hd : (Atom.defined t).holds P I ρ) :
    (Atom.same (.un .not .bool .bool (.un .not .bool .bool t)) t).holds P I ρ := by
  obtain ⟨v, hv⟩ := hd
  have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  cases v with
  | int _ => simp [Value.hasTy] at tv
  | data _ _ => simp [Value.hasTy] at tv
  | bool b =>
  intro u
  constructor
  · intro h
    cases h with
    | un h1 happ =>
      cases h1 with
      | un h2 happ2 =>
        cases Eval.det h2 hv
        simp only [applyUn, Option.some.injEq] at happ2
        subst happ2
        simp only [applyUn, Bool.not_not, Option.some.injEq] at happ
        subst happ
        exact hv
  · intro h
    cases Eval.det h hv
    exact .un (.un hv rfl) (by simp [applyUn])

-- the premises a rule checked against `args.map .defined`
theorem rule_iteDefined {vars : List (Nat × Ty)} {c t e : Term} {ρ : Env}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hρ : Env.wellSorted P ρ vars)
    (hty : typeOf P (paramCtx vars) [] c = some .bool)
    (hc : (Atom.defined c).holds P I ρ) (ht : (Atom.defined t).holds P I ρ) (he : (Atom.defined e).holds P I ρ) :
    (Atom.defined (.ite c t e)).holds P I ρ := by
  obtain ⟨v, hv⟩ := hc
  have tv := Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  cases v with
  | bool b =>
    cases b with
    | true => obtain ⟨w, hw⟩ := ht; exact ⟨w, .iteTrue hv hw⟩
    | false => obtain ⟨w, hw⟩ := he; exact ⟨w, .iteFalse hv hw⟩
  | int _ => simp [Value.hasTy] at tv
  | data _ _ => simp [Value.hasTy] at tv

theorem defs_hold {ρ : Env} {args : List Term} {ds : List Atom}
    (h : ∀ A ∈ ds, A.holds P I ρ) (heq : Atom.beqList ds (args.map .defined) = true) :
    ∀ a ∈ args, ∃ v, Eval P I ρ [] a v := by
  rw [Atom.eq_of_beqList heq] at h
  exact fun a ha => h _ (List.mem_map.mpr ⟨a, ha, rfl⟩)

mutual
  theorem checkDeriv_sound {C : DCtx} (hP : C.P.wellTyped = true) (hI : I.WellTyped C.P) {ρ : Env}
      (hρ : Env.wellSorted C.P ρ C.vars) (hh : ∀ h ∈ C.hyps, h.holds C.P I ρ)
      (hl : ∀ L ∈ C.lemmas, L.HoldsAt C.P I ρ) (hk : ∀ a ∈ C.known, a.holds C.P I ρ) :
      ∀ (d : Deriv) {A : Atom}, checkDeriv C d = some A → A.holds C.P I ρ
    | .hyp i, A, h => by
      simp only [checkDeriv] at h
      exact hh A (List.mem_of_getElem? h)
    | .lemma k args defs prems, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i L hL
        split at h
        · rename_i hcond
          split at h
          · rename_i ds ps hds hps
            split at h
            · rename_i hbeq
              cases h
              simp only [Bool.and_eq_true] at hbeq
              have hdh := checkDerivs_sound hP hI hρ hh hl hk defs hds
              have hph := checkDerivs_sound hP hI hρ hh hl hk prems hps
              rw [Atom.eq_of_beqList hbeq.2] at hph
              exact rule_lemma hP hI hρ (hl L (List.mem_of_getElem? hL)) hcond.1 hcond.2.1 hcond.2.2
                (defs_hold hdh hbeq.1) (fun h hm => hph _ (List.mem_map.mpr ⟨h, hm, rfl⟩))
            · cases h
          · cases h
        · cases h
      · cases h
    | .refl t, A, h => by
      simp only [checkDeriv] at h; cases h; intro v; exact Iff.rfl
    | .symm d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t u hd
        cases h
        have := checkDeriv_sound hP hI hρ hh hl hk d hd
        intro v; exact (this v).symm
      · cases h
    | .trans d₁ d₂, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t u u' w h₁ h₂
        split at h
        · rename_i hu
          cases h
          have e₁ := checkDeriv_sound hP hI hρ hh hl hk d₁ h₁
          have e₂ := checkDeriv_sound hP hI hρ hh hl hk d₂ h₂
          rw [← Term.eq_of_beq hu] at e₂
          intro v; exact (e₁ v).trans (e₂ v)
        · cases h
      · cases h
    | .definedOfSame dSame dDef, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t u u' h₁ h₂
        split at h
        · rename_i hu
          cases h
          have e₁ := checkDeriv_sound hP hI hρ hh hl hk dSame h₁
          have ⟨v, hv⟩ := checkDeriv_sound hP hI hρ hh hl hk dDef h₂
          rw [← Term.eq_of_beq hu] at hv
          exact ⟨v, (e₁ v).mpr hv⟩
        · cases h
      · cases h
    | .rewrite z template dSame d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i a b got h₁ h₂
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true] at hcond
          have e₁ := checkDeriv_sound hP hI hρ hh hl hk dSame h₁
          have e₂ := checkDeriv_sound hP hI hρ hh hl hk d h₂
          rw [Atom.eq_of_beq hcond.2] at e₂
          exact rule_rewrite hcond.1.1 hcond.1.2 e₁ e₂
        · cases h
      · cases h
    | .compute t u fuel, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i hc
        simp only [Bool.and_eq_true] at hc
        split at h
        · rename_i v w hv hw
          split at h
          · rename_i heq
            cases h; subst heq
            have ht := eval_of_closed (I := I) (ρ := ρ) hc.1 hv
            have hu := eval_of_closed (I := I) (ρ := ρ) hc.2 hw
            intro x
            exact ⟨fun hx => by rw [Eval.det hx ht]; exact hu, fun hx => by rw [Eval.det hx hu]; exact ht⟩
          · cases h
        · cases h
      · cases h
    | .computeDefined t fuel, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i hc
        split at h
        · rename_i v hv
          cases h; exact ⟨v, eval_of_closed hc hv⟩
        · cases h
      · cases h
    | .leaf t, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i hleaf; cases h; exact rule_leaf hleaf
      · cases h
    | .ctorDefined d c args defs, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ds hds
        split at h
        · rename_i hbeq
          cases h
          obtain ⟨vs, hvs⟩ := evalList_of_defined (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq)
          exact ⟨_, .ctor hvs⟩
        · cases h
      · cases h
    | .opaqueDefined fn ty args defs, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i F hF
        split at h
        · rename_i hb
          split at h
          · rename_i ds hds
            split at h
            · rename_i hbeq
              cases h
              obtain ⟨vs, hvs⟩ := evalList_of_defined (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq)
              exact ⟨_, .opaqueApp hF (Option.isNone_iff_eq_none.mp hb) hvs⟩
            · cases h
          · cases h
        · cases h
      · cases h
    | .strict d i, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t hd
        split at h
        · rename_i s hs
          cases h; exact rule_strict hs (checkDeriv_sound hP hI hρ hh hl hk d hd)
        · cases h
      · cases h
    | .unfold fn ty args defs, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i F hF
        split at h
        · rename_i body hb
          split at h
          · rename_i hcond
            split at h
            · rename_i ds hds
              split at h
              · rename_i hbeq
                cases h
                exact rule_unfold hF hb hcond.1 hcond.2.1 hcond.2.2
                  (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq)
              · cases h
            · cases h
          · cases h
        · cases h
      · cases h
    | .matchCtor ty d c args arms defs, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i arm harm
        split at h
        · rename_i hsc
          split at h
          · rename_i ds hds
            split at h
            · rename_i hbeq
              cases h
              exact rule_matchCtor harm hsc (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq)
            · cases h
          · cases h
        · cases h
      · cases h
    | .iteTrue c t e d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i got hd
        split at h
        · rename_i hbeq
          cases h
          have := checkDeriv_sound hP hI hρ hh hl hk d hd
          rw [Atom.eq_of_beq hbeq] at this
          exact rule_iteTrue this
        · cases h
      · cases h
    | .iteFalse c t e d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i got hd
        split at h
        · rename_i hbeq
          cases h
          have := checkDeriv_sound hP hI hρ hh hl hk d hd
          rcases Bool.or_eq_true_iff.mp hbeq with hb | hb
          · rw [Atom.eq_of_beq hb] at this
            exact rule_iteFalse this
          · rw [Atom.eq_of_beq hb] at this
            exact rule_iteFalse_not this
        · cases h
      · cases h
    | .eqTrue d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ty argTy a b hd
        cases h; exact rule_eqTrue (checkDeriv_sound hP hI hρ hh hl hk d hd)
      · cases h
    | .eqRefl ty argTy d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t hd
        cases h; exact rule_eqRefl (checkDeriv_sound hP hI hρ hh hl hk d hd)
      · cases h
    | .opDefined t defs guards, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i gs τ hgs hty
        split at h
        · rename_i ds hs hds hhs
          split at h
          · rename_i hbeq
            cases h
            simp only [Bool.and_eq_true] at hbeq
            have hgh := checkDerivs_sound hP hI hρ hh hl hk guards hhs
            rw [Atom.eq_of_beqList hbeq.2] at hgh
            exact rule_opDefined hP hI hρ hty hgs
              (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq.1)
              (fun g hg => hgh _ (List.mem_map.mpr ⟨g, hg, rfl⟩))
          · cases h
        · cases h
      · cases h
    | .iteDefined c t e dc dt de, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i hty
        split at h
        · rename_i a b d ha hb hd
          split at h
          · rename_i hbeq
            cases h
            simp only [Bool.and_eq_true] at hbeq
            have h1 := checkDeriv_sound hP hI hρ hh hl hk dc ha
            have h2 := checkDeriv_sound hP hI hρ hh hl hk dt hb
            have h3 := checkDeriv_sound hP hI hρ hh hl hk de hd
            rw [Atom.eq_of_beq hbeq.1.1] at h1
            rw [Atom.eq_of_beq hbeq.1.2] at h2
            rw [Atom.eq_of_beq hbeq.2] at h3
            exact rule_iteDefined hP hI hρ (by simpa using hty) h1 h2 h3
          · cases h
        · cases h
      · cases h
    | .remBelow t d dPos, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ty aty a b
        split at h
        · rename_i a1 a2 h1 h2
          split at h
          · rename_i hbeq
            cases h
            simp only [Bool.and_eq_true, beq_iff_eq] at hbeq
            obtain ⟨⟨rfl, hb1⟩, hb2⟩ := hbeq
            have e1 := checkDeriv_sound hP hI hρ hh hl hk d h1
            have e2 := checkDeriv_sound hP hI hρ hh hl hk dPos h2
            rw [Atom.eq_of_beq hb1] at e1
            rw [Atom.eq_of_beq hb2] at e2
            exact rule_remBelow e1 e2
          · cases h
        · cases h
      · cases h
    | .divParts a ty c d k, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i w got fact hgot hfact
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, beq_iff_eq, bne_iff_ne, ne_eq] at hcond
          obtain ⟨⟨hty, hc0⟩, hb⟩ := hcond
          have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
          rw [Atom.eq_of_beq hb] at e
          exact rule_divParts hP hI hρ hty hc0 e hfact
        · cases h
      · cases h
    | .sdivParts a ty c d k, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i w got hgot
        split at h
        · rename_i known hkn
          split at h
          · rename_i fact hfact
            split at h
            · rename_i hcond
              cases h
              simp only [Bool.and_eq_true, beq_iff_eq] at hcond
              obtain ⟨hty, hc⟩ := hcond
              have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
              exact rule_sdivParts hP hI hρ hty hc hkn e hfact
            · cases h
          · cases h
        · cases h
      · cases h
    | .shiftAs t d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i a ty fact got hs hgot
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, beq_iff_eq] at hcond
          obtain ⟨hty, hb⟩ := hcond
          have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
          rw [Atom.eq_of_beq hb] at e
          exact rule_shiftAs hP hI hρ hs hty e
        · cases h
      · cases h
    | .sshrParts a ty k d j, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i w got fact hgot hfact
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at hcond
          obtain ⟨⟨hty, hkw⟩, hb⟩ := hcond
          have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
          rw [Atom.eq_of_beq hb] at e
          exact rule_sshrParts hP hI hρ hty hkw e hfact
        · cases h
      · cases h
    | .zeroDiv t d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i op ty aty lty z b got hgot
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, Bool.or_eq_true, beq_iff_eq] at hcond
          obtain ⟨⟨⟨hop, hlt⟩, hz⟩, hb⟩ := hcond
          have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
          rw [Atom.eq_of_beq hb] at e
          exact rule_zeroDiv hop hlt hz e
        · cases h
      · cases h
    | .notNot t d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i got hgot
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, beq_iff_eq] at hcond
          obtain ⟨hty, hb⟩ := hcond
          have e := checkDeriv_sound hP hI hρ hh hl hk d hgot
          rw [Atom.eq_of_beq hb] at e
          exact rule_notNot hP hI hρ hty e
        · cases h
      · cases h
    | .bvDecide hs goal dDef cert, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ps hps
        split at h
        · rename_i Ps G got hPs hG hgot
          split at h
          · rename_i hcond
            cases h
            simp only [Bool.and_eq_true] at hcond
            have hd := checkDeriv_sound hP hI hρ hh hl hk dDef hgot
            rw [Atom.eq_of_beq hcond.1] at hd
            refine Atom.truth_holds.mpr (rule_bvDecide hρ hPs hG hcond.2 ?_ hd)
            intro p hp
            obtain ⟨i, _, hi⟩ := mapM_some_mem hps p hp
            cases hA : C.hyps[i]? with
            | none => simp [hA] at hi
            | some a =>
              simp only [hA, Option.bind_some] at hi
              cases a with
              | defined t => simp [Atom.truthOf?] at hi
              | same t u =>
                cases u <;> simp [Atom.truthOf?] at hi
                rename_i b
                cases b <;> simp at hi
                subst hi
                exact Atom.truth_holds.mp (hh _ (List.mem_of_getElem? hA))
          · cases h
        · cases h
      · cases h
    | .bvAtoms prems zs atoms dAtoms templates goal dDef cert, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i qs τs ds got hqs hτ hds hgot
        split at h
        · rename_i hcond
          split at h
          · rename_i Ps G hPs hG
            split at h
            · rename_i hcert
              cases h
              simp only [Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hcond
              obtain ⟨⟨⟨⟨⟨⟨hnd, hfresh⟩, hlen⟩, hsc⟩, hdb⟩, hqb⟩, hgb⟩ := hcond
              have hd := checkDeriv_sound hP hI hρ hh hl hk dDef hgot
              rw [Atom.eq_of_beq hgb] at hd
              have hall := checkDerivs_sound hP hI hρ hh hl hk dAtoms hds
              rw [Atom.eq_of_beqList hdb] at hall
              have hdefs : ∀ a ∈ atoms, ∃ v, Eval C.P I ρ [] a v :=
                fun a ha => hall (.defined a) (List.mem_map.mpr ⟨a, ha, rfl⟩)
              have hfresh' : ∀ z ∈ zs, (namesOf C.vars).contains z = false := by
                intro z hz
                have := List.all_eq_true.mp hfresh z hz
                simpa using this
              have hsc' : ∀ a ∈ atoms, a.scoped 0 = true := fun a ha => List.all_eq_true.mp hsc a ha
              have hshown := checkDerivs_sound hP hI hρ hh hl hk prems hqs
              rw [Atom.eq_of_beqList hqb] at hshown
              have hps' : ∀ p ∈ templates, Eval C.P I ρ [] (p.subst (substOfList zs atoms)) (.bool true) :=
                fun p hp => Atom.truth_holds.mp (hshown _ (List.mem_map.mpr ⟨p, hp, rfl⟩))
              exact Atom.truth_holds.mpr (rule_bvAtoms hP hI hρ hnd hfresh' hlen hsc' hτ hdefs hPs hG hcert hps' hd)
            · cases h
          · cases h
        · cases h
      · cases h
    | .linAtoms prems zs atoms dAtoms templates goal dDef cert, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i qs τs ds got hqs hτ hds hgot
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hcond
          obtain ⟨⟨⟨⟨⟨⟨⟨hnd, hfresh⟩, hlen⟩, hsc⟩, hdb⟩, hqb⟩, hgb⟩, hlin⟩ := hcond
          have hd := checkDeriv_sound hP hI hρ hh hl hk dDef hgot
          rw [Atom.eq_of_beq hgb] at hd
          have hall := checkDerivs_sound hP hI hρ hh hl hk dAtoms hds
          rw [Atom.eq_of_beqList hdb] at hall
          have hdefs : ∀ a ∈ atoms, ∃ v, Eval C.P I ρ [] a v :=
            fun a ha => hall (.defined a) (List.mem_map.mpr ⟨a, ha, rfl⟩)
          have hfresh' : ∀ z ∈ zs, (namesOf C.vars).contains z = false := by
            intro z hz
            have := List.all_eq_true.mp hfresh z hz
            simpa using this
          have hsc' : ∀ a ∈ atoms, a.scoped 0 = true := fun a ha => List.all_eq_true.mp hsc a ha
          have hshown := checkDerivs_sound hP hI hρ hh hl hk prems hqs
          rw [Atom.eq_of_beqList hqb] at hshown
          have hps' : ∀ p ∈ templates, Eval C.P I ρ [] (p.subst (substOfList zs atoms)) (.bool true) :=
            fun p hp => Atom.truth_holds.mp (hshown _ (List.mem_map.mpr ⟨p, hp, rfl⟩))
          exact Atom.truth_holds.mpr (rule_linAtoms hP hI hρ hnd hfresh' hlen hsc' hτ hdefs hlin hps' hd)
        · cases h
      · cases h
    | .ring w t u dt du, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i e₁ e₂ a₁ a₂ h₁ h₂ hdt hdu
        split at h
        · rename_i hcond
          cases h
          simp only [Bool.and_eq_true] at hcond
          have ht := checkDeriv_sound hP hI hρ hh hl hk dt hdt
          have hu := checkDeriv_sound hP hI hρ hh hl hk du hdu
          rw [Atom.eq_of_beq hcond.1.2] at ht
          rw [Atom.eq_of_beq hcond.2] at hu
          exact rule_ring hρ h₁ h₂ (eq_of_beq hcond.1.1) ht hu
        · cases h
      · cases h
    | .andElim d right, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i a b hd
        cases h
        exact rule_andElim (checkDeriv_sound hP hI hρ hh hl hk d hd) right
      · cases h
    | .fieldDefined d i, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i s hd
        split at h
        · rename_i D ht
          split at h
          · rename_i hone
            split at h
            · rename_i fields hct
              split at h
              · rename_i ty hf
                cases h
                exact rule_fieldDefined hP hI hρ (checkDeriv_sound hP hI hρ hh hl hk d hd) ht hone hct hf
              · cases h
            · cases h
          · cases h
        · cases h
      · cases h
    | .matchDefined ty s arms d defs, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i a ds D hd hds ht
        split at h
        · rename_i hc
          cases h
          simp only [Bool.and_eq_true, beq_iff_eq] at hc
          obtain ⟨⟨⟨ha, hbeq⟩, hsc⟩, hn⟩ := hc
          have hsd := checkDeriv_sound hP hI hρ hh hl hk d hd
          rw [Atom.eq_of_beq ha] at hsd
          exact rule_matchDefined hP hI hρ hsd ht hn hsc
            (defs_hold (checkDerivs_sound hP hI hρ hh hl hk defs hds) hbeq)
        · cases h
      · cases h
    | .ref i, A, h => by
      simp only [checkDeriv] at h
      exact hk A (Array.mem_of_getElem? h)
    | .lets ds body, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ks hks
        exact checkDeriv_sound (C := { C with known := ks }) hP hI hρ hh hl
          (checkLets_sound hP hI hρ hh hl hk ds hks) body h
      · cases h

  -- a `lets` table holds wherever its context does: each entry was checked under the ones before it
  theorem checkLets_sound {C : DCtx} (hP : C.P.wellTyped = true) (hI : I.WellTyped C.P) {ρ : Env}
      (hρ : Env.wellSorted C.P ρ C.vars) (hh : ∀ h ∈ C.hyps, h.holds C.P I ρ)
      (hl : ∀ L ∈ C.lemmas, L.HoldsAt C.P I ρ) (hk : ∀ a ∈ C.known, a.holds C.P I ρ) :
      ∀ (ds : List Deriv) {ks : Array Atom}, checkLets C ds = some ks → ∀ a ∈ ks, a.holds C.P I ρ
    | [], ks, h => by
      simp only [checkLets] at h; cases h; exact hk
    | d :: ds, ks, h => by
      simp only [checkLets] at h
      split at h
      · rename_i a ha
        have hka : ∀ b ∈ ({ C with known := C.known.push a } : DCtx).known, b.holds C.P I ρ := by
          intro b hb
          rcases Array.mem_push.mp hb with hb | rfl
          · exact hk b hb
          · exact checkDeriv_sound hP hI hρ hh hl hk d ha
        exact checkLets_sound (C := { C with known := C.known.push a }) hP hI hρ hh hl hka ds h
      · cases h

  theorem checkDerivs_sound {C : DCtx} (hP : C.P.wellTyped = true) (hI : I.WellTyped C.P) {ρ : Env}
      (hρ : Env.wellSorted C.P ρ C.vars) (hh : ∀ h ∈ C.hyps, h.holds C.P I ρ)
      (hl : ∀ L ∈ C.lemmas, L.HoldsAt C.P I ρ) (hk : ∀ a ∈ C.known, a.holds C.P I ρ) :
      ∀ (ds : List Deriv) {As : List Atom}, checkDerivs C ds = some As → ∀ A ∈ As, A.holds C.P I ρ
    | [], As, h => by simp only [checkDerivs] at h; cases h; intro A hA; cases hA
    | d :: ds, As, h => by
      simp only [checkDerivs] at h
      split at h
      · rename_i a as ha has
        cases h
        intro A hA
        rcases List.mem_cons.mp hA with rfl | hA
        · exact checkDeriv_sound hP hI hρ hh hl hk d ha
        · exact checkDerivs_sound hP hI hρ hh hl hk ds has A hA
      · cases h
end

end EchoKernel
