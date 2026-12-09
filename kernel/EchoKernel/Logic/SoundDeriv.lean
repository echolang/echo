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
    (h : evalTerm P fuel emptyEnv [] t = some v) : Eval P I ρ [] t v := by
  simp only [closedTerm, Bool.and_eq_true] at hc
  exact Eval.frame (p := fun _ => false) (fun _ hi => by cases hi) hc.1 (evalTerm_sound I fuel _ _ t v h)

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
      (hl : ∀ L ∈ C.lemmas, L.HoldsAt C.P I ρ) :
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
              have hdh := checkDerivs_sound hP hI hρ hh hl defs hds
              have hph := checkDerivs_sound hP hI hρ hh hl prems hps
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
        have := checkDeriv_sound hP hI hρ hh hl d hd
        intro v; exact (this v).symm
      · cases h
    | .trans d₁ d₂, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t u u' w h₁ h₂
        split at h
        · rename_i hu
          cases h
          have e₁ := checkDeriv_sound hP hI hρ hh hl d₁ h₁
          have e₂ := checkDeriv_sound hP hI hρ hh hl d₂ h₂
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
          have e₁ := checkDeriv_sound hP hI hρ hh hl dSame h₁
          have ⟨v, hv⟩ := checkDeriv_sound hP hI hρ hh hl dDef h₂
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
          have e₁ := checkDeriv_sound hP hI hρ hh hl dSame h₁
          have e₂ := checkDeriv_sound hP hI hρ hh hl d h₂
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
          obtain ⟨vs, hvs⟩ := evalList_of_defined (defs_hold (checkDerivs_sound hP hI hρ hh hl defs hds) hbeq)
          exact ⟨_, .ctor hvs⟩
        · cases h
      · cases h
    | .strict d i, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t hd
        split at h
        · rename_i s hs
          cases h; exact rule_strict hs (checkDeriv_sound hP hI hρ hh hl d hd)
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
                  (defs_hold (checkDerivs_sound hP hI hρ hh hl defs hds) hbeq)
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
              exact rule_matchCtor harm hsc (defs_hold (checkDerivs_sound hP hI hρ hh hl defs hds) hbeq)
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
          have := checkDeriv_sound hP hI hρ hh hl d hd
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
          have := checkDeriv_sound hP hI hρ hh hl d hd
          rw [Atom.eq_of_beq hbeq] at this
          exact rule_iteFalse this
        · cases h
      · cases h
    | .eqTrue d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i ty argTy a b hd
        cases h; exact rule_eqTrue (checkDeriv_sound hP hI hρ hh hl d hd)
      · cases h
    | .eqRefl ty argTy d, A, h => by
      simp only [checkDeriv] at h
      split at h
      · rename_i t hd
        cases h; exact rule_eqRefl (checkDeriv_sound hP hI hρ hh hl d hd)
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
            have hgh := checkDerivs_sound hP hI hρ hh hl guards hhs
            rw [Atom.eq_of_beqList hbeq.2] at hgh
            exact rule_opDefined hP hI hρ hty hgs
              (defs_hold (checkDerivs_sound hP hI hρ hh hl defs hds) hbeq.1)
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
            have h1 := checkDeriv_sound hP hI hρ hh hl dc ha
            have h2 := checkDeriv_sound hP hI hρ hh hl dt hb
            have h3 := checkDeriv_sound hP hI hρ hh hl de hd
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
            have e1 := checkDeriv_sound hP hI hρ hh hl d h1
            have e2 := checkDeriv_sound hP hI hρ hh hl dPos h2
            rw [Atom.eq_of_beq hb1] at e1
            rw [Atom.eq_of_beq hb2] at e2
            exact rule_remBelow e1 e2
          · cases h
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
            have hd := checkDeriv_sound hP hI hρ hh hl dDef hgot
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
              have hd := checkDeriv_sound hP hI hρ hh hl dDef hgot
              rw [Atom.eq_of_beq hgb] at hd
              have hall := checkDerivs_sound hP hI hρ hh hl dAtoms hds
              rw [Atom.eq_of_beqList hdb] at hall
              have hdefs : ∀ a ∈ atoms, ∃ v, Eval C.P I ρ [] a v :=
                fun a ha => hall (.defined a) (List.mem_map.mpr ⟨a, ha, rfl⟩)
              have hfresh' : ∀ z ∈ zs, (namesOf C.vars).contains z = false := by
                intro z hz
                have := List.all_eq_true.mp hfresh z hz
                simpa using this
              have hsc' : ∀ a ∈ atoms, a.scoped 0 = true := fun a ha => List.all_eq_true.mp hsc a ha
              have hshown := checkDerivs_sound hP hI hρ hh hl prems hqs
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
          have hd := checkDeriv_sound hP hI hρ hh hl dDef hgot
          rw [Atom.eq_of_beq hgb] at hd
          have hall := checkDerivs_sound hP hI hρ hh hl dAtoms hds
          rw [Atom.eq_of_beqList hdb] at hall
          have hdefs : ∀ a ∈ atoms, ∃ v, Eval C.P I ρ [] a v :=
            fun a ha => hall (.defined a) (List.mem_map.mpr ⟨a, ha, rfl⟩)
          have hfresh' : ∀ z ∈ zs, (namesOf C.vars).contains z = false := by
            intro z hz
            have := List.all_eq_true.mp hfresh z hz
            simpa using this
          have hsc' : ∀ a ∈ atoms, a.scoped 0 = true := fun a ha => List.all_eq_true.mp hsc a ha
          have hshown := checkDerivs_sound hP hI hρ hh hl prems hqs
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
          have ht := checkDeriv_sound hP hI hρ hh hl dt hdt
          have hu := checkDeriv_sound hP hI hρ hh hl du hdu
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
        exact rule_andElim (checkDeriv_sound hP hI hρ hh hl d hd) right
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
                exact rule_fieldDefined hP hI hρ (checkDeriv_sound hP hI hρ hh hl d hd) ht hone hct hf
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
          have hsd := checkDeriv_sound hP hI hρ hh hl d hd
          rw [Atom.eq_of_beq ha] at hsd
          exact rule_matchDefined hP hI hρ hsd ht hn hsc
            (defs_hold (checkDerivs_sound hP hI hρ hh hl defs hds) hbeq)
        · cases h
      · cases h

  theorem checkDerivs_sound {C : DCtx} (hP : C.P.wellTyped = true) (hI : I.WellTyped C.P) {ρ : Env}
      (hρ : Env.wellSorted C.P ρ C.vars) (hh : ∀ h ∈ C.hyps, h.holds C.P I ρ)
      (hl : ∀ L ∈ C.lemmas, L.HoldsAt C.P I ρ) :
      ∀ (ds : List Deriv) {As : List Atom}, checkDerivs C ds = some As → ∀ A ∈ As, A.holds C.P I ρ
    | [], As, h => by simp only [checkDerivs] at h; cases h; intro A hA; cases hA
    | d :: ds, As, h => by
      simp only [checkDerivs] at h
      split at h
      · rename_i a as ha has
        cases h
        intro A hA
        rcases List.mem_cons.mp hA with rfl | hA
        · exact checkDeriv_sound hP hI hρ hh hl d ha
        · exact checkDerivs_sound hP hI hρ hh hl ds has A hA
      · cases h
end

end EchoKernel
