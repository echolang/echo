import EchoKernel.Core.Transport

/-
the field stack. a term reaches only as many matches as it is scoped for, so the rest of the stack
cannot change its value; and a match over a constructor is its arm with the constructor's arguments
read in place of the fields, which is what lets a proof take one apart
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

private theorem match_scoped {d : Nat} {ty : Ty} {s : Term} {arms : List Term}
    (h : (Term.match ty s arms).scoped d = true) :
    s.scoped d = true ∧ ∀ a ∈ arms, a.scoped (d + 1) = true := by
  simp only [Term.scoped, Bool.and_eq_true] at h
  exact ⟨h.1, Term.scopedList_iff.mp h.2⟩

private theorem push_agrees {d : Nat} {stk stk' : Stack} (fields : List Value)
    (h : ∀ i, i < d → stk[i]? = stk'[i]?) :
    ∀ i, i < d + 1 → (fields :: stk)[i]? = (fields :: stk')[i]? := by
  intro i hi
  cases i with
  | zero => rfl
  | succ j => simp only [List.getElem?_cons_succ]; exact h j (by omega)

mutual
  theorem Eval.restack {ρ : Env} {stk : Stack} {t : Term} {v : Value} (hu : Eval P I ρ stk t v) :
      ∀ {d : Nat} {stk' : Stack}, t.scoped d = true → (∀ i, i < d → stk[i]? = stk'[i]?) →
        Eval P I ρ stk' t v :=
    match hu with
    | .var => fun _ _ => .var
    | .field hs hf => fun hd hag => by
        simp only [Term.scoped, decide_eq_true_eq] at hd
        exact .field (by rw [← hag _ hd]; exact hs) hf
    | .int => fun _ _ => .int
    | .bool => fun _ _ => .bool
    | .ctor ha => fun hd hag => by
        simp only [Term.scoped] at hd
        exact .ctor (EvalList.restack ha hd hag)
    | .app hf hb ha hl hbody => fun hd hag => by
        simp only [Term.scoped] at hd
        exact .app hf hb (EvalList.restack ha hd hag) hl hbody
    | .opaqueApp hf hb ha => fun hd hag => by
        simp only [Term.scoped] at hd
        exact .opaqueApp hf hb (EvalList.restack ha hd hag)
    | .matchArm (fields := fields) hs ha harm => fun hd hag => by
        have ⟨hds, hda⟩ := match_scoped hd
        exact .matchArm (Eval.restack hs hds hag) ha
          (Eval.restack harm (hda _ (List.mem_of_getElem? ha)) (push_agrees fields hag))
    | .iteTrue htest hthen => fun hd hag => by
        simp only [Term.scoped, Bool.and_eq_true] at hd
        exact .iteTrue (Eval.restack htest hd.1.1 hag) (Eval.restack hthen hd.1.2 hag)
    | .iteFalse htest helse => fun hd hag => by
        simp only [Term.scoped, Bool.and_eq_true] at hd
        exact .iteFalse (Eval.restack htest hd.1.1 hag) (Eval.restack helse hd.2 hag)
    | .un ha e => fun hd hag => by
        simp only [Term.scoped] at hd
        exact .un (Eval.restack ha hd hag) e
    | .bin ha hb e => fun hd hag => by
        simp only [Term.scoped, Bool.and_eq_true] at hd
        exact .bin (Eval.restack ha hd.1 hag) (Eval.restack hb hd.2 hag) e

  theorem EvalList.restack {ρ : Env} {stk : Stack} {ts : List Term} {vs : List Value}
      (hu : EvalList P I ρ stk ts vs) :
      ∀ {d : Nat} {stk' : Stack}, Term.scopedList d ts = true →
        (∀ i, i < d → stk[i]? = stk'[i]?) → EvalList P I ρ stk' ts vs :=
    match hu with
    | .nil => fun _ _ => .nil
    | .cons hv hvs => fun hd hag => by
        simp only [Term.scopedList, Bool.and_eq_true] at hd
        exact .cons (Eval.restack hv hd.1 hag) (EvalList.restack hvs hd.2 hag)
end

-- a term at the top of a law reaches no match, so it means the same under any stack
theorem Eval.closed {ρ : Env} {stk stk' : Stack} {t : Term} {v : Value} (hs : t.scoped 0 = true)
    (h : Eval P I ρ stk t v) : Eval P I ρ stk' t v :=
  Eval.restack h hs (fun _ hi => absurd hi (Nat.not_lt_zero _))

theorem EvalList.closed {ρ : Env} {stk stk' : Stack} {ts : List Term} {vs : List Value}
    (hs : Term.scopedList 0 ts = true) (h : EvalList P I ρ stk ts vs) : EvalList P I ρ stk' ts vs :=
  EvalList.restack h hs (fun _ hi => absurd hi (Nat.not_lt_zero _))

-- what the arguments of a constructor hand its match: each one has its field's value, at any stack
def ArgsHold (P : Program) (I : Interp) (ρ : Env) (args : List Term) (fields : List Value) : Prop :=
  args.length = fields.length ∧
    ∀ (j : Nat) (a : Term) (f : Value), args[j]? = some a → fields[j]? = some f →
      ∀ stk, Eval P I ρ stk a f

private theorem args_some {ρ : Env} {args : List Term} {fields : List Value} (hargs : ArgsHold P I ρ args fields)
    {i : Nat} {f : Value} (hf : fields[i]? = some f) : ∃ a, args[i]? = some a := by
  have hi : i < fields.length := (List.getElem?_eq_some_iff.mp hf).1
  exact ⟨args[i]'(by rw [hargs.1]; exact hi), List.getElem?_eq_getElem _⟩

private theorem field_some {ρ : Env} {args : List Term} {fields : List Value} (hargs : ArgsHold P I ρ args fields)
    {i : Nat} {a : Term} (ha : args[i]? = some a) : ∃ f, fields[i]? = some f := by
  have hi : i < args.length := (List.getElem?_eq_some_iff.mp ha).1
  exact ⟨fields[i]'(by rw [← hargs.1]; exact hi), List.getElem?_eq_getElem _⟩

-- where a reference lands once the fields at depth `pre.length` are taken out of the stack
private theorem lookup_below {pre post : Stack} {fields : List Value} {d : Nat} (hd : d < pre.length) :
    (pre ++ fields :: post)[d]? = (pre ++ post)[d]? := by
  rw [List.getElem?_append_left hd, List.getElem?_append_left hd]

private theorem lookup_at {pre post : Stack} {fields : List Value} :
    (pre ++ fields :: post)[pre.length]? = some fields := by
  rw [List.getElem?_append_right (Nat.le_refl _)]; simp

private theorem lookup_above {pre post : Stack} {fields : List Value} {d : Nat} (hd : pre.length < d) :
    (pre ++ fields :: post)[d]? = (pre ++ post)[d - 1]? := by
  rw [List.getElem?_append_right (by omega), List.getElem?_append_right (by omega)]
  have : d - pre.length = (d - 1 - pre.length) + 1 := by omega
  rw [this, List.getElem?_cons_succ]

private theorem instField_field_fwd {ρ : Env} {args : List Term} {fields : List Value}
    (hargs : ArgsHold P I ρ args fields) {pre post : Stack} {d i : Nat} {ty : Ty} {v : Value}
    (h : Eval P I ρ (pre ++ fields :: post) (.field d i ty) v) :
    Eval P I ρ (pre ++ post) ((Term.field d i ty).instField pre.length args) v := by
  cases h with
  | field hs hf =>
    simp only [Term.instField]
    split
    · rename_i hd; rw [lookup_below hd] at hs; exact .field hs hf
    · split
      · rename_i hd; subst hd
        rw [lookup_at] at hs; cases hs
        obtain ⟨a, ha⟩ := args_some hargs hf
        rw [ha]; exact hargs.2 _ _ _ ha hf _
      · rename_i hlt hne
        rw [lookup_above (by omega)] at hs; exact .field hs hf

private theorem instField_field_back {ρ : Env} {args : List Term} {fields : List Value}
    (hargs : ArgsHold P I ρ args fields) {pre post : Stack} {d i : Nat} {ty : Ty} {v : Value}
    (h : Eval P I ρ (pre ++ post) ((Term.field d i ty).instField pre.length args) v) :
    Eval P I ρ (pre ++ fields :: post) (.field d i ty) v := by
  simp only [Term.instField] at h
  split at h
  · rename_i hd
    cases h with
    | field hs hf => rw [← lookup_below hd] at hs; exact .field hs hf
  · split at h
    · rename_i hd; subst hd
      cases ha : args[i]? with
      | none => rw [ha] at h; exact absurd h Eval.stop_none
      | some a =>
        rw [ha] at h
        obtain ⟨f, hf⟩ := field_some hargs ha
        rw [Eval.det h (hargs.2 _ _ _ ha hf _)]
        exact .field lookup_at hf
    · rename_i hlt hne
      cases h with
      | field hs hf => rw [← lookup_above (by omega)] at hs; exact .field hs hf

mutual
  theorem Eval.instField_fwd {ρ : Env} {args : List Term} {fields : List Value}
      (hargs : ArgsHold P I ρ args fields) {stk : Stack} {t : Term} {v : Value}
      (hu : Eval P I ρ stk t v) :
      ∀ (pre post : Stack), stk = pre ++ fields :: post →
        Eval P I ρ (pre ++ post) (t.instField pre.length args) v :=
    match hu with
    | .var => fun _ _ _ => .var
    | .field hs hf => fun pre post hstk => by
        subst hstk; exact instField_field_fwd hargs (.field hs hf)
    | .int => fun _ _ _ => .int
    | .bool => fun _ _ _ => .bool
    | .ctor ha => fun pre post hstk => by
        simp only [Term.instField]; exact .ctor (EvalList.instField_fwd hargs ha pre post hstk)
    | .app hf hb ha hl hbody => fun pre post hstk => by
        simp only [Term.instField]; exact .app hf hb (EvalList.instField_fwd hargs ha pre post hstk) hl hbody
    | .opaqueApp hf hb ha => fun pre post hstk => by
        simp only [Term.instField]; exact .opaqueApp hf hb (EvalList.instField_fwd hargs ha pre post hstk)
    | .matchArm (fields := fs) hs ha harm => fun pre post hstk => by
        simp only [Term.instField]
        refine .matchArm (Eval.instField_fwd hargs hs pre post hstk) ?_
          (Eval.instField_fwd hargs harm (fs :: pre) post (by rw [hstk]; rfl))
        rw [Term.instFieldList_eq_map, List.getElem?_map, ha]; rfl
    | .iteTrue htest hthen => fun pre post hstk => by
        simp only [Term.instField]
        exact .iteTrue (Eval.instField_fwd hargs htest pre post hstk) (Eval.instField_fwd hargs hthen pre post hstk)
    | .iteFalse htest helse => fun pre post hstk => by
        simp only [Term.instField]
        exact .iteFalse (Eval.instField_fwd hargs htest pre post hstk) (Eval.instField_fwd hargs helse pre post hstk)
    | .un ha e => fun pre post hstk => by
        simp only [Term.instField]; exact .un (Eval.instField_fwd hargs ha pre post hstk) e
    | .bin ha hb e => fun pre post hstk => by
        simp only [Term.instField]
        exact .bin (Eval.instField_fwd hargs ha pre post hstk) (Eval.instField_fwd hargs hb pre post hstk) e

  theorem EvalList.instField_fwd {ρ : Env} {args : List Term} {fields : List Value}
      (hargs : ArgsHold P I ρ args fields) {stk : Stack} {ts : List Term} {vs : List Value}
      (hu : EvalList P I ρ stk ts vs) :
      ∀ (pre post : Stack), stk = pre ++ fields :: post →
        EvalList P I ρ (pre ++ post) (Term.instFieldList pre.length args ts) vs :=
    match hu with
    | .nil => fun _ _ _ => .nil
    | .cons hv hvs => fun pre post hstk => by
        simp only [Term.instFieldList]
        exact .cons (Eval.instField_fwd hargs hv pre post hstk) (EvalList.instField_fwd hargs hvs pre post hstk)
end

mutual
  theorem Eval.instField_back {ρ : Env} {args : List Term} {fields : List Value}
      (hargs : ArgsHold P I ρ args fields) {stk : Stack} {u : Term} {v : Value}
      (hu : Eval P I ρ stk u v) :
      ∀ (pre post : Stack), stk = pre ++ post → ∀ t : Term, t.instField pre.length args = u →
        Eval P I ρ (pre ++ fields :: post) t v :=
    match hu with
    | .var => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .var)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
        exact .var
    | .field hs hf => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .field hs hf)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .int => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .int)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
        exact .int
    | .bool => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .bool)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
        exact .bool
    | .ctor ha => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .ctor ha)
        case ctor d c xs =>
          simp only [Term.instField, Term.ctor.injEq] at ht
          obtain ⟨rfl, rfl, hxs⟩ := ht
          exact .ctor (EvalList.instField_back hargs ha pre post hstk xs hxs)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .app hf hb ha hl hbody => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .app hf hb ha hl hbody)
        case app fn ty xs =>
          simp only [Term.instField, Term.app.injEq] at ht
          obtain ⟨rfl, rfl, hxs⟩ := ht
          exact .app hf hb (EvalList.instField_back hargs ha pre post hstk xs hxs) hl hbody
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .opaqueApp hf hb ha => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .opaqueApp hf hb ha)
        case app fn ty xs =>
          simp only [Term.instField, Term.app.injEq] at ht
          obtain ⟨rfl, rfl, hxs⟩ := ht
          exact .opaqueApp hf hb (EvalList.instField_back hargs ha pre post hstk xs hxs)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .matchArm (fields := fs) hs ha harm => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .matchArm hs ha harm)
        case «match» ty s arms =>
          simp only [Term.instField, Term.match.injEq] at ht
          obtain ⟨rfl, hseq, harms⟩ := ht
          rw [← harms, Term.instFieldList_eq_map, List.getElem?_map, Option.map_eq_some_iff] at ha
          obtain ⟨a, harc, haeq⟩ := ha
          exact .matchArm (Eval.instField_back hargs hs pre post hstk s hseq) harc
            (Eval.instField_back hargs harm (fs :: pre) post (by rw [hstk]; rfl) a haeq)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .iteTrue htest hthen => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .iteTrue htest hthen)
        case ite c a b =>
          simp only [Term.instField, Term.ite.injEq] at ht
          exact .iteTrue (Eval.instField_back hargs htest pre post hstk c ht.1)
            (Eval.instField_back hargs hthen pre post hstk a ht.2.1)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .iteFalse htest helse => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .iteFalse htest helse)
        case ite c a b =>
          simp only [Term.instField, Term.ite.injEq] at ht
          exact .iteFalse (Eval.instField_back hargs htest pre post hstk c ht.1)
            (Eval.instField_back hargs helse pre post hstk b ht.2.2)
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .un ha e => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .un ha e)
        case un op ty aty a =>
          simp only [Term.instField, Term.un.injEq] at ht
          obtain ⟨rfl, rfl, rfl, haeq⟩ := ht
          exact .un (Eval.instField_back hargs ha pre post hstk a haeq) e
        all_goals (simp only [Term.instField] at ht <;> cases ht)
    | .bin ha hb e => fun pre post hstk t ht => by
        cases t
        case field => subst hstk; exact instField_field_back hargs (by rw [ht]; exact .bin ha hb e)
        case bin op ty aty a b =>
          simp only [Term.instField, Term.bin.injEq] at ht
          obtain ⟨rfl, rfl, rfl, haeq, hbeq⟩ := ht
          exact .bin (Eval.instField_back hargs ha pre post hstk a haeq) (Eval.instField_back hargs hb pre post hstk b hbeq) e
        all_goals (simp only [Term.instField] at ht <;> cases ht)

  theorem EvalList.instField_back {ρ : Env} {args : List Term} {fields : List Value}
      (hargs : ArgsHold P I ρ args fields) {stk : Stack} {us : List Term} {vs : List Value}
      (hu : EvalList P I ρ stk us vs) :
      ∀ (pre post : Stack), stk = pre ++ post → ∀ ts : List Term,
        Term.instFieldList pre.length args ts = us → EvalList P I ρ (pre ++ fields :: post) ts vs :=
    match hu with
    | .nil => fun _ _ _ ts ht => by
        cases ts with
        | nil => exact .nil
        | cons t ts => simp [Term.instFieldList] at ht
    | .cons hv hvs => fun pre post hstk ts ht => by
        cases ts with
        | nil => simp [Term.instFieldList] at ht
        | cons t ts =>
          simp only [Term.instFieldList, List.cons.injEq] at ht
          exact .cons (Eval.instField_back hargs hv pre post hstk t ht.1) (EvalList.instField_back hargs hvs pre post hstk ts ht.2)
end

end EchoKernel
