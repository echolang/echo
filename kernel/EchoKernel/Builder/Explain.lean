import EchoKernel.Builder.Cert

/-
why a certificate was refused: the first step `checkProof` does not take, in words. untrusted and
never a verdict - it walks the proof the way the checker does and stops where the checker would
-/

namespace EchoKernel.Builder

open EchoKernel EchoKernel.Wire

def atomText (a : Atom) : String := (atomOut a).render

def derivText (d : Deriv) : String :=
  let text := (derivOut d).render
  if text.length > 160 then (text.take 160).toString ++ " ..." else text

mutual
  partial def explain (P : Program) (laws : List Sequent) : List Sequent → Sequent → Proof → Option String
    | locals, s, .close d =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
      | some a =>
        if a.beq s.goal then none
        else some s!"close: the derivation shows {atomText a}, and the goal is {atomText s.goal}"
      | none => some s!"close: the derivation {derivText d} is refused"
    | locals, s, .cut a d p =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
      | some got =>
        if got.beq a then (explain P laws locals { s with hyps := s.hyps ++ [a] } p).map (s!"after cut {atomText a}: " ++ ·)
        else some s!"cut: the derivation shows {atomText got}, and the cut names {atomText a}"
      | none => some s!"cut: the derivation {derivText d} is refused"
    | locals, s, .split x gen fresh cases =>
      match s.vars.lookup x with
      | some (.data d) =>
        match P.datatypes[d]? with
        | some D =>
          let names := namesOf s.vars
          let bad := fun i => i == x || gen.contains i || fresh.flatten.contains i
          if !(names.Nodup && gen.all (fun g => names.contains g && g != x) &&
              fresh.flatten.Nodup && fresh.flatten.all (fun f => !names.contains f) &&
              s.atoms.all (·.varsIn names.contains)) then
            some s!"split on {x}: its generalized or fresh variables clash with the sequent's"
          else explainCases P laws (locals.filter (·.untouched bad)) s x d gen 0 D.ctors fresh cases
        | none => some s!"split on {x}: datatype {d} does not exist"
      | _ => some s!"split on {x}: the sequent has no variable {x} of a datatype"
    | locals, s, .boolCases t d pt pf =>
      if !(t.scoped 0 && typeOf P (paramCtx s.vars) [] t == some .bool) then
        some s!"boolCases: {(termOut t).render} is not a boolean of the sequent"
      else
        match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
        | some got =>
          if !got.beq (.defined t) then some s!"boolCases: the derivation shows {atomText got}, not that the condition is defined"
          else
            match explain P laws locals { s with hyps := s.hyps ++ [Atom.truth t] } pt with
            | some why => some s!"boolCases, true: {why}"
            | none => (explain P laws locals { s with hyps := s.hyps ++ [.same t (.bool false)] } pf).map (s!"boolCases, false: " ++ ·)
        | none => some s!"boolCases: the derivation {derivText d} is refused"
    | locals, s, .induct m k gen d body =>
      match typeOf P (paramCtx s.vars) [] m with
      | some (.int w false) =>
        let names := namesOf s.vars
        let kept := locals.filter (·.untouched (fun i => i == k || gen.contains i))
        if names.contains k then some s!"induct: {k} is a variable of the sequent already"
        else if !(m.varsIn names.contains && s.atoms.all (·.varsIn names.contains)) then
          some "induct: the measure or the sequent names a variable the sequent does not have"
        else
          match checkDeriv ⟨P, s.vars, s.hyps, laws ++ kept, #[]⟩ d with
          | some got =>
            if !got.beq (.defined m) then some s!"induct: the derivation shows {atomText got}, not that the measure is defined"
            else (explain P laws (kept ++ [inductHyp s m k (.int w false) gen]) (inductBody s m k (.int w false)) body).map
              (s!"induct on {(termOut m).render}: " ++ ·)
          | none => some s!"induct: the derivation {derivText d} is refused"
      | _ => some s!"induct: {(termOut m).render} is not an unsigned integer of the sequent"
    | locals, s, .name t z d body =>
      match typeOf P (paramCtx s.vars) [] t with
      | some τ =>
        let names := namesOf s.vars
        if names.contains z then some s!"name: {z} is a variable of the sequent already"
        else if !(t.scoped 0 && t.varsIn names.contains && s.atoms.all (·.varsIn names.contains)) then
          some "name: the term or the sequent names a variable the sequent does not have"
        else
          match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
          | some got =>
            if !got.beq (.defined t) then some s!"name: the derivation shows {atomText got}, not that the term is defined"
            else (explain P laws (locals.filter (·.untouched (· == z))) (nameBody s t z τ) body).map
              (s!"name {(termOut t).render}: " ++ ·)
          | none => some s!"name: the derivation {derivText d} is refused"
      | none => some s!"name: {(termOut t).render} has no type in the sequent"
    | _, s, .theory k sh =>
      if !seqShapeOk P sh then some s!"theory: the functions are not the sequence theory's"
      else match sh.fact k with
        | some L =>
          if L.params == s.vars && Atom.beqList L.sequent.hyps s.hyps && L.sequent.goal.beq s.goal then none
          else some s!"theory: fact {k} is not this sequent"
        | none => some s!"theory: there is no fact {k} over these functions"
    | locals, s, .lemma L pL body =>
      let names := namesOf s.vars
      let own := namesOf L.vars
      if !own.all (fun i => !names.contains i) then some "lemma: one of its variables is a variable of the sequent"
      else if !s.atoms.all (·.varsIn names.contains) then
        some "lemma: the sequent names a variable it does not have"
      else
        match explain P laws (locals.filter (·.untouched own.contains))
            { vars := s.vars ++ L.vars, hyps := s.hyps ++ L.hyps, goal := L.goal } pL with
        | some why => some s!"lemma {atomText L.goal}: {why}"
        | none => (explain P laws (locals ++ [L]) s body).map (s!"after lemma {atomText L.goal}: " ++ ·)

  partial def explainCases (P : Program) (laws : List Sequent) (locals : List Sequent) (s : Sequent) (x d : Nat)
      (gen : List Nat) : Nat → List Constructor → List (List Nat) → List Proof → Option String
    | _, [], [], [] => none
    | c, C :: cs, names :: fresh, p :: ps =>
      if names.length != C.fields.length then some s!"split on {x}, case {c}: {names.length} fresh names for {C.fields.length} fields"
      else
        let (caseSeq, ihs) := splitCase s x d c gen names C.fields
        match explain P laws (locals ++ ihs) caseSeq p with
        | some why => some s!"split on {x}, case {c}: {why}"
        | none => explainCases P laws locals s x d gen (c + 1) cs fresh ps
    | c, _, _, _ => some s!"split on {x}: the cases stop matching the constructors at case {c}"
end

-- the first refused step of a certificate for `law`, given what it may use
def explainLaw (P : Program) (known : List Sequent) (law : Law) (proof : Proof) : String :=
  if !law.wellFormed P then "the law itself is not well formed"
  else (explain P known [] law.sequent proof).getD "every step checks"

end EchoKernel.Builder
