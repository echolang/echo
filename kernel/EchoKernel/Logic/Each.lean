import EchoKernel.Logic.SoundProof
import EchoKernel.Logic.Instance

/-
a verdict per item. a law that fails does not join what later laws may use, so one bad certificate
costs that law and the laws that lean on it, never the others. a law's assumptions are known to its own
proof alone, and a law that has any joins nothing: it holds only where they do. what it does join is
the generic laws, by the position of its verdict, and an instance item reads one of those at a type,
`instance_sound` discharging its assumptions there, and joins what later laws may use as a law does.
a law with assumptions joins one more thing: the facts known under them, which a later law making
every one of those assumptions too may use, after its own
-/

namespace EchoKernel

-- one assumption of a law: parameters, premises and claim, as `Law.assumptions` reads it
abbrev Assumption := List (Nat × Ty) × List Term × Term

def Assumption.beq (a b : Assumption) : Bool :=
  a.1 == b.1 && Term.beqList a.2.1 b.2.1 && a.2.2.beq b.2.2

theorem Assumption.eq_of_beq {a b : Assumption} (h : a.beq b = true) : a = b := by
  obtain ⟨p, ps, c⟩ := a
  obtain ⟨q, qs, d⟩ := b
  simp only [Assumption.beq, Bool.and_eq_true, beq_iff_eq] at h
  rw [h.1.1, Term.eq_of_beqList h.1.2, Term.eq_of_beq h.2]

-- a fact proven under assumptions, with them
abbrev Scoped := List Assumption × Sequent

-- each assumption of `inner` is one `law` makes too
def Law.makes (law : Law) (inner : List Assumption) : Bool :=
  inner.all fun a => law.assumes.any a.beq

-- the facts known under assumptions `law` makes every one of
def scopedFor (under : List Scoped) (law : Law) : List Sequent :=
  (under.filter fun e => law.makes e.1).map (·.2)

def checkOne (P : Program) (known : List Sequent) (under : List Scoped) (law : Law) (proof : Proof) : Bool :=
  law.wellFormed P && law.assumptions.all (Law.wellFormed P) &&
    checkProof P (known ++ law.assumptions.map Law.sequent ++ scopedFor under law) [] law.sequent proof

-- what a law adds to what later laws may use once it is taken
def Law.joins (law : Law) (ok : Bool) : Bool := ok && law.assumes.isEmpty

-- what a law with assumptions adds to what a later law making them may use
def Law.scopes (law : Law) (ok : Bool) : Bool := ok && !law.assumes.isEmpty

-- a law taken, which an instance item may read at a type: one over carriers holds of every reading of
-- them, whether or not it assumes anything of them
def Law.isGeneric (_law : Law) (ok : Bool) : Bool := ok

-- one thing a run checks: a law and its proof, or the generic law at verdict `generic` read at a type
inductive Item where
  | law (law : Law) (proof : Proof)
  | inst (generic : Nat) (map : InstMap) (stated : Law)

-- an instance item's verdict: the generic law it names was taken, and the instance checks
def instOk (P : Program) (axioms : List Law) (known : List Sequent) (generic : List (Nat × Law)) (j : Nat)
    (M : InstMap) (stated : Law) : Bool :=
  match generic.lookup j with
  | some G => stated.wellFormed P && instCheck P axioms known G M stated
  | none => false

def checkEach.go (P : Program) (axioms : List Law) (known : List Sequent) (under : List Scoped)
    (generic : List (Nat × Law)) (n : Nat) : List Item → List Bool
  | [] => []
  | .law law proof :: rest =>
    let ok := checkOne P known under law proof
    ok :: checkEach.go P axioms (if law.joins ok then known ++ [law.sequent] else known)
      (if law.scopes ok then under ++ [(law.assumes, law.sequent)] else under)
      (if law.isGeneric ok then generic ++ [(n, law)] else generic) (n + 1) rest
  | .inst j M stated :: rest =>
    let ok := instOk P axioms known generic j M stated
    ok :: checkEach.go P axioms (if ok then known ++ [stated.sequent] else known) under generic (n + 1) rest

def checkEach (P : Program) (axioms : List Law) (items : List Item) : List Bool :=
  if P.checkable && axioms.all (Law.wellFormed P) then checkEach.go P axioms (axioms.map Law.sequent) [] [] 0 items
  else items.map fun _ => false

-- the same verdicts one item at a time, for a builder that needs to know what each item it adds may use.
-- `gate` is what `checkEach` asks of the program and its axioms, asked once
structure Progress where
  gate : Bool
  known : List Sequent
  under : List Scoped := []
  verdicts : List Bool := []
  generic : List (Nat × Law) := []

def Progress.start (P : Program) (axioms : List Law) : Progress :=
  { gate := P.checkable && axioms.all (Law.wellFormed P), known := axioms.map Law.sequent }

-- a law refused by the gate `checkEach` applies is refused here too
def Progress.step (P : Program) (pr : Progress) (law : Law) (proof : Proof) : Progress :=
  let ok := pr.gate && checkOne P pr.known pr.under law proof
  { gate := pr.gate
    known := if law.joins ok then pr.known ++ [law.sequent] else pr.known
    under := if law.scopes ok then pr.under ++ [(law.assumes, law.sequent)] else pr.under
    verdicts := pr.verdicts ++ [ok]
    generic := if law.isGeneric ok then pr.generic ++ [(pr.verdicts.length, law)] else pr.generic }

-- the generic law at verdict `j`, read at the type `M` names
def Progress.stepInst (P : Program) (axioms : List Law) (pr : Progress) (j : Nat) (M : InstMap) (stated : Law) :
    Progress :=
  let ok := pr.gate && instOk P axioms pr.known pr.generic j M stated
  { gate := pr.gate, known := if ok then pr.known ++ [stated.sequent] else pr.known, under := pr.under, verdicts := pr.verdicts ++ [ok]
    generic := pr.generic }

def Progress.stepItem (P : Program) (axioms : List Law) (pr : Progress) : Item → Progress
  | .law law proof => pr.step P law proof
  | .inst j M stated => pr.stepInst P axioms j M stated

theorem Progress.steps_go (P : Program) (axioms : List Law) :
    ∀ (items : List Item) (pr : Progress), pr.gate = true →
      (items.foldl (fun pr item => pr.stepItem P axioms item) pr).verdicts =
        pr.verdicts ++ checkEach.go P axioms pr.known pr.under pr.generic pr.verdicts.length items
  | [], pr, _ => by simp [checkEach.go]
  | .law law proof :: rest, pr, hgate => by
    simp only [List.foldl_cons]
    rw [Progress.steps_go P axioms rest _ (by simpa only [Progress.stepItem, Progress.step] using hgate)]
    simp only [Progress.stepItem, Progress.step, hgate, Bool.true_and, checkEach.go, List.append_assoc,
      List.singleton_append, List.length_append, List.length_singleton]
  | .inst j M stated :: rest, pr, hgate => by
    simp only [List.foldl_cons]
    rw [Progress.steps_go P axioms rest _ (by simpa only [Progress.stepItem, Progress.stepInst] using hgate)]
    simp only [Progress.stepItem, Progress.stepInst, hgate, Bool.true_and, checkEach.go, List.append_assoc,
      List.singleton_append, List.length_append, List.length_singleton]

theorem Progress.steps_refused (P : Program) (axioms : List Law) :
    ∀ (items : List Item) (pr : Progress), pr.gate = false →
      (items.foldl (fun pr item => pr.stepItem P axioms item) pr).verdicts = pr.verdicts ++ items.map fun _ => false
  | [], pr, _ => by simp
  | item :: rest, pr, hgate => by
    simp only [List.foldl_cons]
    rw [Progress.steps_refused P axioms rest _ (by cases item <;> simpa only [Progress.stepItem, Progress.step, Progress.stepInst] using hgate)]
    cases item <;>
      simp only [Progress.stepItem, Progress.step, Progress.stepInst, hgate, Bool.false_and, List.map_cons,
        List.append_assoc, List.singleton_append]

-- stepping through every item from the start gives exactly `checkEach`'s verdicts
theorem Progress.steps_eq (P : Program) (axioms : List Law) (items : List Item) :
    (items.foldl (fun pr item => pr.stepItem P axioms item) (Progress.start P axioms)).verdicts =
      checkEach P axioms items := by
  unfold checkEach
  split
  · rename_i h; rw [Progress.steps_go P axioms items _ (by simpa only [Progress.start] using h)]; rfl
  · rename_i h; rw [Progress.steps_refused P axioms items _ (by simpa only [Progress.start, Bool.not_eq_true] using h)]; rfl

-- the laws an assumption list states, as `Law.assumptions` reads them
def assumedLaws (A : List Assumption) : List Law :=
  A.map fun (params, premises, claim) => { params, premises, claim }

theorem Law.assumptions_eq (law : Law) : law.assumptions = assumedLaws law.assumes := rfl

-- a fact known under assumptions holds wherever they do
def Scoped.Valid (P : Program) (I : Interp) (e : Scoped) : Prop :=
  (∀ a ∈ assumedLaws e.1, a.Holds P I) → e.2.Valid P I

-- where `law`'s assumptions hold, so do those of a fact it makes every assumption of
theorem scopedFor_valid {P : Program} {I : Interp} {under : List Scoped} {law : Law}
    (hscoped : ∀ e ∈ under, e.Valid P I) (hassumed : ∀ a ∈ law.assumptions, a.Holds P I) :
    ∀ L ∈ scopedFor under law, L.Valid P I := by
  intro L hL
  obtain ⟨e, he, rfl⟩ := List.mem_map.mp hL
  have hin := (List.mem_filter.mp he)
  refine hscoped e hin.1 ?_
  intro a ha
  obtain ⟨x, hx, rfl⟩ := List.mem_map.mp ha
  have hall := hin.2
  simp only [Law.makes, List.all_eq_true] at hall
  obtain ⟨y, hy, hxy⟩ := List.any_eq_true.mp (hall x hx)
  have := Assumption.eq_of_beq hxy
  subst this
  exact hassumed _ (List.mem_map.mpr ⟨x, hy, rfl⟩)

theorem checkOne_sound {P : Program} {I : Interp} {known : List Sequent} {under : List Scoped} {law : Law}
    {proof : Proof} (hP : P.wellTyped = true) (hI : I.WellTyped P) (hknown : ∀ L ∈ known, L.Valid P I)
    (hscoped : ∀ e ∈ under, e.Valid P I) (hassumed : ∀ a ∈ law.assumptions, a.Holds P I)
    (h : checkOne P known under law proof = true) : law.sequent.Valid P I := by
  simp only [checkOne, Bool.and_eq_true] at h
  have hall : ∀ L ∈ known ++ law.assumptions.map Law.sequent ++ scopedFor under law, L.Valid P I := by
    intro L hL
    rcases List.mem_append.mp hL with hL | hL
    · rcases List.mem_append.mp hL with hL | hL
      · exact hknown L hL
      · obtain ⟨a, ha, rfl⟩ := List.mem_map.mp hL
        exact Law.valid_of_holds (hassumed a ha)
    · exact scopedFor_valid hscoped hassumed L hL
  exact fun ρ hρ hh => checkProof_sound hP hI hall proof [] law.sequent h.2 ρ hρ (fun _ hL => by cases hL) hh

-- what an item answered `true` says: a law holds wherever its assumptions do, an instance holds
def Item.Holds (P : Program) (axioms : List Law) : Item → Prop
  | .law L _ => ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → L.HoldsAssuming P I
  | .inst _ _ L => ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → L.Holds P I

-- a fact every reading the axioms allow makes valid
def Sequent.ValidUnder (P : Program) (axioms : List Law) (L : Sequent) : Prop :=
  ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → L.Valid P I

theorem lookup_mem {β : Type} : ∀ {l : List (Nat × β)} {j : Nat} {b : β}, l.lookup j = some b → (j, b) ∈ l
  | [], _, _, h => by simp at h
  | (k, c) :: l, j, b, h => by
    simp only [List.lookup] at h
    by_cases hj : j = k
    · subst hj; simp at h; subst h; simp
    · have : (j == k) = false := by simpa using hj
      simp only [this] at h
      exact List.mem_cons_of_mem _ (lookup_mem h)

-- a fact every reading the axioms allow makes valid wherever its assumptions hold
def Scoped.ValidUnder (P : Program) (axioms : List Law) (e : Scoped) : Prop :=
  ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → e.Valid P I

theorem checkEach.go_sound {P : Program} {axioms : List Law} (hP : P.wellTyped = true) :
    ∀ (items : List Item) (known : List Sequent) (under : List Scoped) (generic : List (Nat × Law)) (n : Nat),
      (∀ L ∈ known, L.ValidUnder P axioms) →
      (∀ e ∈ under, e.ValidUnder P axioms) →
      (∀ g ∈ generic, ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → g.2.HoldsAssuming P I) →
      ∀ (i : Nat) (item : Item), items[i]? = some item →
        (checkEach.go P axioms known under generic n items)[i]? = some true → item.Holds P axioms
  | [], _, _, _, _, _, _, _, i, _, h, _ => by simp at h
  | .law law' proof' :: rest, known, under, generic, n, hknown, hscoped, hgen, i, item, hitem, hok => by
    have hsound : checkOne P known under law' proof' = true → ∀ I : Interp, I.WellTyped P →
        (∀ a ∈ axioms, a.Holds P I) → law'.HoldsAssuming P I :=
      fun hc I hI hax hassumed => Law.holds_of_valid (checkOne_sound hP hI (fun L hL => hknown L hL I hI hax)
        (fun e he => hscoped e he I hI hax) hassumed hc)
    cases i with
    | zero =>
      simp only [List.getElem?_cons_zero, Option.some.injEq] at hitem
      subst hitem
      simp only [checkEach.go, List.getElem?_cons_zero, Option.some.injEq] at hok
      exact hsound hok
    | succ i =>
      simp only [List.getElem?_cons_succ] at hitem
      simp only [checkEach.go, List.getElem?_cons_succ] at hok
      refine checkEach.go_sound hP rest _ _ _ _ ?_ ?_ ?_ i item hitem hok
      · split
        · rename_i hc
          simp only [Law.joins, Bool.and_eq_true, List.isEmpty_iff] at hc
          intro L hL
          rcases List.mem_append.mp hL with hL | hL
          · exact hknown L hL
          · rw [List.mem_singleton] at hL; subst hL
            intro I hI hax
            exact Law.valid_of_holds (hsound hc.1 I hI hax (fun a ha => by
              simp only [Law.assumptions, hc.2, List.map_nil, List.not_mem_nil] at ha))
        · exact hknown
      · split
        · rename_i hc
          simp only [Law.scopes, Bool.and_eq_true] at hc
          intro e he
          rcases List.mem_append.mp he with he | he
          · exact hscoped e he
          · rw [List.mem_singleton] at he; subst he
            intro I hI hax hassumed
            exact Law.valid_of_holds (hsound hc.1 I hI hax (by rw [Law.assumptions_eq]; exact hassumed))
        · exact hscoped
      · split
        · rename_i hc
          simp only [Law.isGeneric] at hc
          intro g hg
          rcases List.mem_append.mp hg with hg | hg
          · exact hgen g hg
          · rw [List.mem_singleton] at hg; subst hg; exact hsound hc
        · exact hgen
  | .inst j M stated :: rest, known, under, generic, n, hknown, hscoped, hgen, i, item, hitem, hok => by
    have hsound : instOk P axioms known generic j M stated = true → ∀ I : Interp, I.WellTyped P →
        (∀ a ∈ axioms, a.Holds P I) → stated.Holds P I := by
      intro hc I hI hax
      unfold instOk at hc
      split at hc
      · rename_i G hG
        simp only [Bool.and_eq_true] at hc
        exact instance_sound hc.2 (hgen _ (lookup_mem hG)) hI hax (fun L hL => hknown L hL I hI hax)
      · cases hc
    cases i with
    | zero =>
      simp only [List.getElem?_cons_zero, Option.some.injEq] at hitem
      subst hitem
      simp only [checkEach.go, List.getElem?_cons_zero, Option.some.injEq] at hok
      exact hsound hok
    | succ i =>
      simp only [List.getElem?_cons_succ] at hitem
      simp only [checkEach.go, List.getElem?_cons_succ] at hok
      refine checkEach.go_sound hP rest _ _ _ _ ?_ hscoped hgen i item hitem hok
      split
      · rename_i hc
        intro L hL
        rcases List.mem_append.mp hL with hL | hL
        · exact hknown L hL
        · rw [List.mem_singleton] at hL; subst hL
          exact fun I hI hax => Law.valid_of_holds (hsound hc I hI hax)
      · exact hknown

theorem checkEach.item_sound {P : Program} {axioms : List Law} {items : List Item} {i : Nat} {item : Item}
    (hitem : items[i]? = some item) (h : (checkEach P axioms items)[i]? = some true) : item.Holds P axioms := by
  unfold checkEach at h
  split at h
  · rename_i hc
    simp only [Bool.and_eq_true] at hc
    exact checkEach.go_sound (Program.checkable_typed hc.1) items _ [] [] 0
      (fun L hL I _ hax => by
        obtain ⟨a, ha, rfl⟩ := List.mem_map.mp hL
        exact Law.valid_of_holds (hax a ha))
      (fun e he => by cases he)
      (fun g hg => by cases hg) i item hitem h
  · simp only [List.getElem?_map] at h
    cases items[i]? <;> simp at h

theorem checkEach.gate {P : Program} {axioms : List Law} {items : List Item} {i : Nat}
    (h : (checkEach P axioms items)[i]? = some true) : P.checkable = true := by
  unfold checkEach at h
  split at h
  · rename_i hc; simp only [Bool.and_eq_true] at hc; exact hc.1
  · simp only [List.getElem?_map] at h
    cases items[i]? <;> simp at h

-- the law an item is about
def Item.stated : Item → Law
  | .law L _ => L
  | .inst _ _ L => L

-- an item answered `true` is well formed, whatever its proof
theorem checkEach.go_wellFormed {P : Program} {axioms : List Law} : ∀ (items : List Item) (known : List Sequent)
    (under : List Scoped) (generic : List (Nat × Law)) (n i : Nat) (item : Item), items[i]? = some item →
      (checkEach.go P axioms known under generic n items)[i]? = some true →
        item.stated.wellFormed P = true
  | [], _, _, _, _, _, _, h, _ => by simp at h
  | .law law proof :: rest, known, under, generic, n, i, item, hitem, hok => by
    cases i with
    | zero =>
      simp only [List.getElem?_cons_zero, Option.some.injEq] at hitem
      subst hitem
      simp only [checkEach.go, List.getElem?_cons_zero, Option.some.injEq, checkOne, Bool.and_eq_true] at hok
      exact hok.1.1
    | succ i =>
      simp only [List.getElem?_cons_succ] at hitem
      simp only [checkEach.go, List.getElem?_cons_succ] at hok
      exact checkEach.go_wellFormed rest _ _ _ _ i item hitem hok
  | .inst j M stated :: rest, known, under, generic, n, i, item, hitem, hok => by
    cases i with
    | zero =>
      simp only [List.getElem?_cons_zero, Option.some.injEq] at hitem
      subst hitem
      simp only [checkEach.go, List.getElem?_cons_zero, Option.some.injEq, instOk] at hok
      split at hok
      · simp only [Bool.and_eq_true] at hok; exact hok.1
      · cases hok
    | succ i =>
      simp only [List.getElem?_cons_succ] at hitem
      simp only [checkEach.go, List.getElem?_cons_succ] at hok
      exact checkEach.go_wellFormed rest _ _ _ _ i item hitem hok

theorem checkEach.item_env {P : Program} {axioms : List Law} {items : List Item} {i : Nat} {item : Item}
    (hitem : items[i]? = some item) (h : (checkEach P axioms items)[i]? = some true) :
    ∃ ρ : Env, Env.wellSorted P ρ item.stated.params := by
  have hP := checkEach.gate h
  unfold checkEach at h
  split at h
  · exact Law.wellFormed_env hP (checkEach.go_wellFormed items _ _ _ _ i item hitem h)
  · simp only [List.getElem?_map] at h
    cases items[i]? <;> simp at h

/-
**what `proven` says of a law.** three things, and the first two are what the third is worth: there is a
reading of the functions with no body, the law's parameters have values, and under every such reading
that keeps the axioms the law holds wherever its own assumptions do. that some reading keeps the axioms,
and that some type keeps a generic law's assumptions, is said by neither: echoc's report names both
-/
theorem checkEach_sound {P : Program} {axioms : List Law} {items : List Item} {i : Nat}
    {law : Law} {proof : Proof} (hitem : items[i]? = some (.law law proof))
    (h : (checkEach P axioms items)[i]? = some true) :
    (∃ I : Interp, I.WellTyped P) ∧ (∃ ρ : Env, Env.wellSorted P ρ law.params) ∧
      ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → (∀ a ∈ law.assumptions, a.Holds P I) →
        law.Holds P I :=
  ⟨Program.checkable_interp (checkEach.gate h), checkEach.item_env hitem h, checkEach.item_sound hitem h⟩

-- an instance answered `true` holds under the axioms: the generic law's assumptions are discharged
theorem checkEach_inst_sound {P : Program} {axioms : List Law} {items : List Item} {i : Nat}
    {j : Nat} {M : InstMap} {stated : Law} (hitem : items[i]? = some (.inst j M stated))
    (h : (checkEach P axioms items)[i]? = some true) :
    (∃ I : Interp, I.WellTyped P) ∧ (∃ ρ : Env, Env.wellSorted P ρ stated.params) ∧
      ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → stated.Holds P I :=
  ⟨Program.checkable_interp (checkEach.gate h), checkEach.item_env hitem h, checkEach.item_sound hitem h⟩

end EchoKernel
