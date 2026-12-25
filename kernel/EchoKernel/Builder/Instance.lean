import EchoKernel.Logic.InstanceDefs
import EchoKernel.Builder.Norm

/-
untrusted: the map an instance line leaves to the builder. echoc names each carrier's sort and the
generic law's target beside its instance; the rest is found by walking the generic law and the stated
instance side by side, then each pair of bodies the walk reaches. what this finds is only offered:
`instCheck` decides
-/

namespace EchoKernel.Builder

structure Walk where
  M : InstMap
  -- function pairs whose bodies are still to be walked
  pending : List (Nat × Nat) := []

-- two sorts that stand for each other: a carrier for its instance sort, a datatype over carriers for
-- the one standing for it, anything else for itself
def Walk.sort (W : Walk) (ty ty' : Ty) : Option Walk :=
  match ty with
  | .data d =>
    match W.M.carriers.lookup d with
    | some τ => if τ == ty' then some W else none
    | none =>
      match ty' with
      | .data d' =>
        if d == d' then some W else
        match W.M.sorts.lookup d with
        | some e => if e == d' then some W else none
        | none => some { W with M := { W.M with sorts := W.M.sorts ++ [(d, d')] } }
      | _ => none
  | _ => if ty == ty' then some W else none

def Walk.fn (W : Walk) (f f' : Nat) : Option Walk :=
  match W.M.fns.lookup f with
  | some g => if g == f' then some W else none
  | none => some { M := { W.M with fns := W.M.fns ++ [(f, f')] }, pending := W.pending ++ [(f, f')] }

mutual
  partial def Walk.term (W : Walk) : Term → Term → Option Walk
    | .var i ty, .var i' ty' => if i == i' then W.sort ty ty' else none
    | .field d i ty, .field d' i' ty' => if d == d' && i == i' then W.sort ty ty' else none
    | .int ty b, .int ty' b' => if ty == ty' && b == b' then some W else none
    | .bool b, .bool b' => if b == b' then some W else none
    | .ctor d c args, .ctor d' c' args' =>
      if c == c' then (W.sort (.data d) (.data d')).bind (·.terms args args') else none
    | .app f ty args, .app f' ty' args' => do
      let W ← W.fn f f'
      let W ← W.sort ty ty'
      W.terms args args'
    | .match ty s arms, .match ty' s' arms' => do
      let W ← W.sort ty ty'
      let W ← W.term s s'
      W.terms arms arms'
    | .ite c t e, .ite c' t' e' => do
      let W ← W.term c c'
      let W ← W.term t t'
      W.term e e'
    | .un op ty a x, .un op' ty' a' x' =>
      if op == op' then do
        let W ← W.sort ty ty'
        let W ← W.sort a a'
        W.term x x'
      else none
    | .bin op ty a x y, .bin op' ty' a' x' y' =>
      if op == op' then do
        let W ← W.sort ty ty'
        let W ← W.sort a a'
        let W ← W.term x x'
        W.term y y'
      else none
    | .stop ty, .stop ty' => W.sort ty ty'
    | _, _ => none

  partial def Walk.terms (W : Walk) : List Term → List Term → Option Walk
    | [], [] => some W
    | t :: ts, t' :: ts' => (W.term t t').bind (·.terms ts ts')
    | _, _ => none
end

def Walk.params (W : Walk) : List (Nat × Ty) → List (Nat × Ty) → Option Walk
  | [], [] => some W
  | (i, ty) :: ps, (i', ty') :: ps' => if i == i' then (W.sort ty ty').bind (·.params ps ps') else none
  | _, _ => none

-- an answer read where its domain holds: `if D(x) then o(x) else stop`, both without a body
def partialShape (P : Program) (F : Function) : Option (Nat × Nat) :=
  match F.body with
  | some (.ite (.app D .bool _) (.app o _ _) (.stop _)) =>
    match P.functions[D]?, P.functions[o]?, F.body with
    | some FD, some Fo, some b =>
      if FD.body.isNone && Fo.body.isNone && b.beq (partialBody F D o) then some (D, o) else none
    | _, _, _ => none
  | _ => none

-- every pair the walk reached, each pair of bodies walked in turn, an answer read where its domain holds excepted
partial def Walk.close (P : Program) (W : Walk) : Nat → Option Walk
  | 0 => if W.pending.isEmpty then some W else none
  | fuel + 1 =>
    match W.pending with
    | [] => some W
    | (g, g') :: rest =>
      let W := { W with pending := rest }
      match P.functions[g]?, P.functions[g']? with
      | some F, some F' => do
        let W ← W.params F.params F'.params
        let W ← W.sort F.result F'.result
        let W ← match partialShape P F with
          | some (D, o) =>
            if g' == g then none
            else if W.M.domains.any (·.1 == g) then some W
            else some { W with M := { W.M with domains := W.M.domains ++ [(g, D, o)] } }
          | none =>
            match F.body, F'.body with
            | some b, some b' => W.term b b'
            | none, _ => some W
            | some _, none => none
        W.close P fuel
      | _, _ => none

-- a datatype over a mapped sort that nothing the walk met names, standing for the one of the same shape
def sameShape (P : Program) (M : InstMap) (d : Nat) (D : Datatype) (d' : Nat) : Bool :=
  d' != d &&
  match P.datatypes[d']? with
  | some D' => D'.ctors.length == D.ctors.length &&
      (D.ctors.zip D'.ctors).all fun (C, C') => C'.fields == C.fields.map M.ty
  | none => false

def unmapped (P : Program) (M : InstMap) : Option (Nat × Nat) :=
  (List.range P.datatypes.length).findSome? fun d =>
    if !M.plain (.data d) then none else
    match P.datatypes[d]? with
    | some D =>
      if D.ctors.all (·.fields.all M.plain) then none else
      match (List.range P.datatypes.length).find? (sameShape P M d D) with
      | some d' => some (d, d')
      | none => none
    | none => none

def Walk.datatypes (P : Program) (W : Walk) : Nat → Walk
  | 0 => W
  | fuel + 1 =>
    match unmapped P W.M with
    | some pair => Walk.datatypes P { W with M := { W.M with sorts := W.M.sorts ++ [pair] } } fuel
    | none => W

-- the map an instance of `G` stated as `stated` reads under, from the one echoc wrote: the stated
-- premises open with what each parameter of a handed carrier's sort is handed with
def instanceMap (P : Program) (G stated : Law) (written : InstMap) : Option InstMap := do
  let handed := written.handedPremises G.params
  if !Term.beqList handed (stated.premises.take handed.length) then none
  let W : Walk := { M := written, pending := written.fns }
  let W ← W.params G.params stated.params
  let W ← W.terms G.premises (stated.premises.drop handed.length)
  let W ← W.term G.claim stated.claim
  let W ← W.close P (P.functions.length * P.functions.length + 1)
  return (W.datatypes P (P.datatypes.length + 1)).M

-- the answer whose body reads only where `D` holds
def answerOfDomain (P : Program) (D : Nat) : Option (Nat × Function) :=
  (List.range P.functions.length).findSome? fun g =>
    match P.functions[g]? with
    | some F =>
      match partialShape P F with
      | some (D', _) => if D' == D then some (g, F) else none
      | none => none
    | none => none

-- an assumption walked against a law already known: what its instance at the type would be, which
-- maps the answers it reads that the generic law's own walk never met
def Walk.against (P : Program) (W : Walk) (A : Law) (S : Sequent) : Option Walk := do
  let hyps ← S.hyps.mapM Atom.truthOf?
  let goal ← S.goal.truthOf?
  let handed := (W.M.handedPremises A.params).length
  if hyps.length != handed + A.premises.length then none
  let claim := match A.claim with
    | .app D .bool args =>
      match answerOfDomain P D with
      | some (g, F) => .bin .eq .bool F.result (.app g F.result args) (.app g F.result args)
      | none => A.claim
    | c => c
  let W ← W.params A.params S.vars
  let W ← W.terms A.premises (hyps.drop handed)
  let W ← W.term claim goal
  W.close P (P.functions.length * P.functions.length + 1)

-- the map completed for each assumption whose instance it cannot state yet, by the first known law it reads as
def completeForAssumptions (P : Program) (G : Law) (known : List Sequent) (M : InstMap) : InstMap := Id.run do
  let mut M := M
  for A in G.assumptions do
    if (A.instAssumed M P).isSome then continue
    if let some W := known.findSome? fun S => Walk.against P { M := M } A S then
      M := W.M
  return (Walk.datatypes P { M := M } (P.datatypes.length + 1)).M

-- each answer of a carrier and the function standing for it at the instance
def instanceAnswers (P : Program) (M : InstMap) : List (Nat × Nat) :=
  M.fns.filter fun (g, _) => M.answer P g

-- a closed term of a sort, the value the checker finds of it
def witnessTerm (P : Program) (τ : Ty) : Option Term := P.sortValue τ >>= (valueTerm P · τ)

end EchoKernel.Builder
