import EchoKernel.Logic.SoundProof

/-
a verdict per law. a law that fails does not join what later laws may use, so one bad certificate
costs that law and the laws that lean on it, never the others
-/

namespace EchoKernel

def checkOne (P : Program) (known : List Sequent) (law : Law) (proof : Proof) : Bool :=
  law.wellFormed P && checkProof P known [] law.sequent proof

def checkEach.go (P : Program) (known : List Sequent) : List (Law × Proof) → List Bool
  | [] => []
  | (law, proof) :: rest =>
    let ok := checkOne P known law proof
    ok :: checkEach.go P (if ok then known ++ [law.sequent] else known) rest

def checkEach (P : Program) (axioms : List Law) (items : List (Law × Proof)) : List Bool :=
  if P.checkable && axioms.all (Law.wellFormed P) then checkEach.go P (axioms.map Law.sequent) items
  else items.map fun _ => false

-- the same verdicts one law at a time, for a builder that needs to know what each law it adds may use
structure Progress where
  known : List Sequent
  verdicts : List Bool := []

def Progress.start (P : Program) (axioms : List Law) : Progress :=
  { known := axioms.map Law.sequent }

-- a law refused by the gate `checkEach` applies is refused here too
def Progress.step (P : Program) (axioms : List Law) (pr : Progress) (law : Law) (proof : Proof) : Progress :=
  let ok := P.checkable && axioms.all (Law.wellFormed P) && checkOne P pr.known law proof
  { known := if ok then pr.known ++ [law.sequent] else pr.known, verdicts := pr.verdicts ++ [ok] }

theorem Progress.steps_go (P : Program) (axioms : List Law) (hgate : (P.checkable && axioms.all (Law.wellFormed P)) = true) :
    ∀ (items : List (Law × Proof)) (pr : Progress),
      (items.foldl (fun pr item => pr.step P axioms item.1 item.2) pr).verdicts = pr.verdicts ++ checkEach.go P pr.known items
  | [], pr => by simp [checkEach.go]
  | (law, proof) :: rest, pr => by
    simp only [List.foldl_cons]
    rw [Progress.steps_go P axioms hgate rest]
    simp only [Progress.step, hgate, Bool.true_and, checkEach.go, List.append_assoc, List.singleton_append]

theorem Progress.steps_refused (P : Program) (axioms : List Law) (hgate : (P.checkable && axioms.all (Law.wellFormed P)) = false) :
    ∀ (items : List (Law × Proof)) (pr : Progress),
      (items.foldl (fun pr item => pr.step P axioms item.1 item.2) pr).verdicts = pr.verdicts ++ items.map fun _ => false
  | [], pr => by simp
  | (law, proof) :: rest, pr => by
    simp only [List.foldl_cons]
    rw [Progress.steps_refused P axioms hgate rest]
    simp only [Progress.step, hgate, Bool.false_and, List.map_cons, List.append_assoc, List.singleton_append]

-- stepping through every item from the start gives exactly `checkEach`'s verdicts
theorem Progress.steps_eq (P : Program) (axioms : List Law) (items : List (Law × Proof)) :
    (items.foldl (fun pr item => pr.step P axioms item.1 item.2) (Progress.start P axioms)).verdicts =
      checkEach P axioms items := by
  unfold checkEach
  split
  · rename_i h; rw [Progress.steps_go P axioms h]; rfl
  · rename_i h; rw [Progress.steps_refused P axioms (by simpa using h)]; rfl

theorem checkOne_sound {P : Program} {I : Interp} {known : List Sequent} {law : Law} {proof : Proof}
    (hP : P.wellTyped = true) (hI : I.WellTyped P) (hknown : ∀ L ∈ known, L.Valid P I)
    (h : checkOne P known law proof = true) : law.sequent.Valid P I := by
  simp only [checkOne, Bool.and_eq_true] at h
  exact fun ρ hρ hh => checkProof_sound hP hI hknown proof [] law.sequent h.2 ρ hρ (fun _ hL => by cases hL) hh

theorem checkEach.go_sound {P : Program} {I : Interp} (hP : P.wellTyped = true) (hI : I.WellTyped P) :
    ∀ (items : List (Law × Proof)) (known : List Sequent), (∀ L ∈ known, L.Valid P I) →
      ∀ (i : Nat) (law : Law) (proof : Proof), items[i]? = some (law, proof) →
        (checkEach.go P known items)[i]? = some true → law.Holds P I
  | [], _, _, i, _, _, h, _ => by simp at h
  | (law', proof') :: rest, known, hknown, i, law, proof, hitem, hok => by
    have hvalid : checkOne P known law' proof' = true → law'.sequent.Valid P I :=
      checkOne_sound hP hI hknown
    cases i with
    | zero =>
      simp only [List.getElem?_cons_zero, Option.some.injEq, Prod.mk.injEq] at hitem
      obtain ⟨rfl, rfl⟩ := hitem
      simp only [checkEach.go, List.getElem?_cons_zero, Option.some.injEq] at hok
      exact Law.holds_of_valid (hvalid hok)
    | succ i =>
      simp only [List.getElem?_cons_succ] at hitem
      simp only [checkEach.go, List.getElem?_cons_succ] at hok
      refine checkEach.go_sound hP hI rest _ ?_ i law proof hitem hok
      split
      · rename_i hc
        intro L hL
        rcases List.mem_append.mp hL with hL | hL
        · exact hknown L hL
        · rw [List.mem_singleton] at hL; subst hL; exact hvalid hc
      · exact hknown

-- a law answered `true` holds under the axioms
theorem checkEach_sound {P : Program} {axioms : List Law} {items : List (Law × Proof)} {i : Nat}
    {law : Law} {proof : Proof} (hitem : items[i]? = some (law, proof))
    (h : (checkEach P axioms items)[i]? = some true) :
    ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → law.Holds P I := by
  intro I hI hax
  unfold checkEach at h
  split at h
  · rename_i hc
    simp only [Bool.and_eq_true] at hc
    exact checkEach.go_sound hc.1 hI items _ (fun L hL => by
      obtain ⟨a, ha, rfl⟩ := List.mem_map.mp hL
      exact Law.valid_of_holds (hax a ha)) i law proof hitem h
  · simp only [List.getElem?_map] at h
    cases items[i]? <;> simp at h

end EchoKernel
