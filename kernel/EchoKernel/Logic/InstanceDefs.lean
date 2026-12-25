import EchoKernel.Logic.SoundProof

/-
a law proven at a type parameter's carrier, read at one type. the carrier is a datatype of countably
many values nothing takes apart, and each requirement's answer a function with no body: the map says
which sort stands for each carrier, which datatype and function over carriers stands for which at the
instance. the check here is what `instance_sound` rests on, and it is all computed
-/

namespace EchoKernel

structure InstMap where
  carriers : List (Nat × Ty) := []
  sorts : List (Nat × Nat) := []
  fns : List (Nat × Nat) := []
  -- what a value of an instance sort is handed with: premises over one variable, and a closed term of
  -- the sort they are shown of
  handed : List (Ty × Nat × List Term × Term) := []
  -- each answer read only where its domain holds: the answer, its predicate D and its answering function o
  domains : List (Nat × Nat × Nat) := []
  deriving Repr, Inhabited

namespace InstMap

-- a sort no carrier is in: read alike at the carrier and at the instance
def plain (M : InstMap) : Ty → Bool
  | .data d => (M.carriers.lookup d).isNone && (M.sorts.lookup d).isNone
  | _ => true

-- the sort standing for one at the instance
def ty (M : InstMap) : Ty → Ty
  | .data d =>
    match M.carriers.lookup d with
    | some τ => τ
    | none => .data ((M.sorts.lookup d).getD d)
  | t => t

def carrier (M : InstMap) (d : Nat) : Bool := (M.carriers.lookup d).isSome

-- the premises a value of a carrier's sort is handed with at the instance, over their variable
def handedPred (M : InstMap) : Ty → Option (Nat × List Term)
  | .data d =>
    match M.carriers.lookup d with
    | some τ => (M.handed.lookup τ).map fun (z, ps, _) => (z, ps)
    | none => none
  | _ => none

-- what a variable of a sort at the carrier is handed with at the instance
def handedAt (M : InstMap) (i : Nat) (ty : Ty) : List Term :=
  match M.handedPred ty with
  | some (z, ps) => ps.map (·.subst (single z (.var i (M.ty ty))))
  | none => []

def handedPremises (M : InstMap) (params : List (Nat × Ty)) : List Term :=
  params.flatMap fun p => M.handedAt p.1 p.2

-- the answer a domain's predicate (true) or answering function (false) stands for
def partOf (M : InstMap) (n : Nat) : Option (Nat × Bool) :=
  M.domains.findSome? fun (g, D, o) => if n == D then some (g, true) else if n == o then some (g, false) else none

end InstMap

-- the body of an answer read only where its domain holds
def partialBody (F : Function) (D o : Nat) : Term :=
  let xs := F.params.map fun (i, ty) => Term.var i ty
  .ite (.app D .bool xs) (.app o F.result xs) (.stop F.result)

-- the sort a typed term has, read off its annotations
def Term.synTy : Term → Ty
  | .var _ ty | .field _ _ ty | .int ty _ | .app _ ty _ | .match ty _ _ | .un _ ty _ _
  | .bin _ ty _ _ _ | .stop ty => ty
  | .bool _ => .bool
  | .ctor d _ _ => .data d
  | .ite _ t _ => t.synTy

-- the same term at the instance. refused: building or taking apart a carrier's value, and a call of
-- a function the map does not name
mutual
  def Term.inst (M : InstMap) : Term → Option Term
    | .var i ty => some (.var i (M.ty ty))
    | .field d i ty => some (.field d i (M.ty ty))
    | .int ty b => some (.int ty b)
    | .bool b => some (.bool b)
    | .ctor d c args =>
      if M.carrier d then none else
      match Term.instList M args with
      | some args' => some (.ctor ((M.sorts.lookup d).getD d) c args')
      | none => none
    | .app f ty args =>
      match M.fns.lookup f, Term.instList M args with
      | some g, some args' => some (.app g (M.ty ty) args')
      | _, _ => none
    | .match ty s arms =>
      match s.synTy with
      | .data d =>
        if M.carrier d then none else
        match s.inst M, Term.instList M arms with
        | some s', some arms' => some (.match (M.ty ty) s' arms')
        | _, _ => none
      | _ => none
    | .ite c t e =>
      match c.inst M, t.inst M, e.inst M with
      | some c', some t', some e' => some (.ite c' t' e')
      | _, _, _ => none
    | .un op ty a x =>
      match x.inst M with
      | some x' => some (.un op (M.ty ty) (M.ty a) x')
      | none => none
    | .bin op ty a x y =>
      match x.inst M, y.inst M with
      | some x', some y' => some (.bin op (M.ty ty) (M.ty a) x' y')
      | _, _ => none
    | .stop ty => some (.stop (M.ty ty))

  def Term.instList (M : InstMap) : List Term → Option (List Term)
    | [] => some []
    | t :: ts =>
      match t.inst M, Term.instList M ts with
      | some t', some ts' => some (t' :: ts')
      | _, _ => none
end

-- no carrier compared, and every call one of `S`'s: what an assumption may read
mutual
  def Term.eqFree (M : InstMap) (S : List Nat) : Term → Bool
    | .ctor _ _ args => Term.eqFreeList M S args
    | .app f _ args => S.contains f && Term.eqFreeList M S args
    | .match _ s arms => s.eqFree M S && Term.eqFreeList M S arms
    | .ite c t e => c.eqFree M S && t.eqFree M S && e.eqFree M S
    | .un _ _ _ x => x.eqFree M S
    | .bin op _ a x y => (op != .eq || M.plain a) && x.eqFree M S && y.eqFree M S
    | _ => true

  def Term.eqFreeList (M : InstMap) (S : List Nat) : List Term → Bool
    | [] => true
    | t :: ts => t.eqFree M S && Term.eqFreeList M S ts
end

-- every call one of `S`'s
mutual
  def Term.callsIn (S : List Nat) : Term → Bool
    | .ctor _ _ args => Term.callsInList S args
    | .app f _ args => S.contains f && Term.callsInList S args
    | .match _ s arms => s.callsIn S && Term.callsInList S arms
    | .ite c t e => c.callsIn S && t.callsIn S && e.callsIn S
    | .un _ _ _ x => x.callsIn S
    | .bin _ _ _ x y => x.callsIn S && y.callsIn S
    | _ => true

  def Term.callsInList (S : List Nat) : List Term → Bool
    | [] => true
    | t :: ts => t.callsIn S && Term.callsInList S ts
end

-- the functions a term calls, a found set only: what is trusted is `callsIn` over it
mutual
  def Term.calls' : Term → List Nat
    | .ctor _ _ args => Term.callsList' args
    | .app f _ args => f :: Term.callsList' args
    | .match _ s arms => s.calls' ++ Term.callsList' arms
    | .ite c t e => c.calls' ++ t.calls' ++ e.calls'
    | .un _ _ _ x => x.calls'
    | .bin _ _ _ x y => x.calls' ++ y.calls'
    | _ => []

  def Term.callsList' : List Term → List Nat
    | [] => []
    | t :: ts => t.calls' ++ Term.callsList' ts
end

-- the functions reached from `seen` through every body, for at most `fuel` rounds
def reachFrom (P : Program) : Nat → List Nat → List Nat
  | 0, seen => seen
  | fuel + 1, seen =>
    let next := seen.flatMap fun g => match P.functions[g]? with
      | some F => match F.body with
        | some b => b.calls'
        | none => []
      | none => []
    let fresh := (next.filter (!seen.contains ·)).eraseDups
    if fresh.isEmpty then seen else reachFrom P fuel (seen ++ fresh)

-- every body of `S` calls only into `S`
def closedIn (P : Program) (S : List Nat) (ok : Term → Bool) : Bool :=
  S.all fun g => match P.functions[g]? with
    | some F => match F.body with
      | some b => ok b
      | none => true
    | none => true

-- a carrier's datatype is `first | next(itself)`, and its instance sort has a value
def carrierShape (d : Nat) (D : Datatype) : Bool :=
  match D.ctors with
  | [C₀, C₁] => C₀.fields.isEmpty && C₁.fields == [.data d]
  | _ => false

def dataOk (P : Program) (M : InstMap) : Bool :=
  M.carriers.all (fun (d, _) =>
    match P.datatypes[d]?, M.carriers.lookup d with
    | some D, some τ => carrierShape d D && (P.sortValue τ).isSome
    | _, _ => false) &&
  M.sorts.all (fun (d, _) =>
    M.carrier d ||
    match P.datatypes[d]?, P.datatypes[(M.sorts.lookup d).getD d]? with
    | some D, some D' => D'.ctors.length == D.ctors.length &&
        (D.ctors.zip D'.ctors).all fun (C, C') => C'.fields == C.fields.map M.ty
    | _, _ => false) &&
  (List.range P.datatypes.length).all fun d =>
    !(M.plain (.data d)) ||
    match P.datatypes[d]? with
    | some D => D.ctors.all (·.fields.all M.plain)
    | none => true

-- what the builder proves of a function to say it answers wherever its arguments are, handed as
-- `premises` say
def Law.totalOf (F : Function) (fn : Nat) (premises : List Term := []) : Law :=
  let call := Term.app fn F.result (F.params.map fun (i, ty) => .var i ty)
  { params := F.params, premises, claim := .bin .eq .bool F.result call call }

-- what the builder proves of an answer whose value is handed, a premise `p` over `z` at a time:
-- handed arguments, a handed answer
def Law.keepsOf (F : Function) (fn z : Nat) (p : Term) (premises : List Term) : Law :=
  let call := Term.app fn F.result (F.params.map fun (i, ty) => .var i ty)
  { params := F.params, premises, claim := p.subst (single z call) }

-- that a call of `fn` at its own parameters has a value
def Law.definedCall (F : Function) (fn : Nat) : Term :=
  let call := Term.app fn F.result (F.params.map fun (i, ty) => .var i ty)
  .bin .eq .bool F.result call call

def Sequent.beq (s t : Sequent) : Bool :=
  s.vars == t.vars && Atom.beqList s.hyps t.hyps && s.goal.beq t.goal

-- an answer read where its domain holds stands for any instance function, keeping what its sort is handed with
def partialOk (P : Program) (M : InstMap) (known : List Sequent) (F F' : Function) (g g' : Nat) (b : Term) : Bool :=
  g' != g && (F'.params.map (·.1)).Nodup &&
  match M.domains.lookup g with
  | some (D, o) =>
    b.beq (partialBody F D o) &&
    match M.handedPred F.result with
    | some (z, ps) =>
      let premises := M.handedPremises F.params ++ [Law.definedCall F' g']
      ps.all fun p => known.any ((Law.keepsOf F' g' z p premises).sequent.beq ·)
    | none => true
  | none => false

-- a function over carriers and the one standing for it: the same body at the instance, or for one
-- without a body, the same intrinsic or an instance function shown total at handed arguments, its
-- answer handed where its sort is. an answer read where its domain holds is `partialOk`
def corrOk (P : Program) (M : InstMap) (known : List Sequent) (g g' : Nat) : Bool :=
  match P.functions[g]?, P.functions[g']? with
  | some F, some F' =>
    F'.params == F.params.map (fun p => (p.1, M.ty p.2)) && F'.result == M.ty F.result &&
    match F.body, F'.body with
    | some b, some b' =>
      match b.inst M with
      | some b'' => b''.beq b'
      | none => partialOk P M known F F' g g' b
    | some b, none => partialOk P M known F F' g g' b
    | none, _ =>
      if g' == g then F.params.all (M.plain ·.2) && M.plain F.result
      else
        let handed := M.handedPremises F.params
        (F'.params.map (·.1)).Nodup && known.any ((Law.totalOf F' g' handed).sequent.beq ·) &&
        match M.handedPred F.result with
        | some (z, ps) => ps.all fun p => known.any ((Law.keepsOf F' g' z p handed).sequent.beq ·)
        | none => true
  | _, _ => false

-- an answer of a carrier that the instance reads through another function
def InstMap.answer (P : Program) (M : InstMap) (g : Nat) : Bool :=
  match M.fns.lookup g, P.functions[g]? with
  | some g', some F => F.body.isNone && g' != g
  | _, _ => false

-- each domain's two functions are bodiless, unmapped, its own, and over its answer's sorts
def domainsOk (P : Program) (M : InstMap) : Bool :=
  M.domains.all fun (g, D, o) =>
    (M.fns.lookup D).isNone && (M.fns.lookup o).isNone && (M.fns.lookup g).isSome &&
    M.domains.lookup g == some (D, o) && M.partOf D == some (g, true) && M.partOf o == some (g, false) &&
    match P.functions[g]?, P.functions[D]?, P.functions[o]? with
    | some F, some FD, some Fo =>
      FD.body.isNone && Fo.body.isNone && FD.result == .bool && Fo.result == F.result &&
      FD.params.map (·.2) == F.params.map (·.2) && Fo.params.map (·.2) == F.params.map (·.2) &&
      (P.sortValue F.result).isSome
    | _, _, _ => false

def Law.inst (M : InstMap) (G : Law) : Option Law :=
  match G.premises.mapM (Term.inst M), G.claim.inst M with
  | some premises, some claim =>
    let handed := M.handedPremises G.params
    some { params := G.params.map (fun p => (p.1, M.ty p.2)), premises := handed ++ premises, claim := claim }
  | _, _ => none

-- an assumption at the instance; one claiming a domain at its arguments claims the instance's call has a value
def Law.instAssumed (M : InstMap) (P : Program) (A : Law) : Option Law :=
  match A.claim with
  | .app D .bool args =>
    match M.partOf D, A.premises.mapM (Term.inst M), Term.instList M args with
    | some (g, true), some premises, some args' =>
      match M.fns.lookup g, P.functions[g]? with
      | some g', some F =>
        let call := Term.app g' (M.ty F.result) args'
        some { params := A.params.map (fun p => (p.1, M.ty p.2)), premises := M.handedPremises A.params ++ premises,
               claim := .bin .eq .bool (M.ty F.result) call call }
      | _, _ => none
    | _, _, _ => A.inst M
  | _ => A.inst M

def Law.terms (L : Law) : List Term := L.claim :: L.premises

-- the statement of a law as it is compared: its parameters, premises and claim
def Law.sameStatement (L L' : Law) : Bool :=
  L.params == L'.params && Term.beqList L.premises L'.premises && L.claim.beq L'.claim

-- that some value of a handed sort is handed: a closed term of the sort has a value, and each premise
-- holds of it
def definedLaw (τ : Ty) (t : Term) : Law := { params := [], premises := [], claim := .bin .eq .bool τ t t }

def witnessLaw (z : Nat) (p t : Term) : Law := { params := [], premises := [], claim := p.subst (single z t) }

-- each handed sort's premises over their variable alone, with a handed value, and no datatype over
-- carriers holding a handed carrier
def handedOk (P : Program) (M : InstMap) (known : List Sequent) : Bool :=
  M.handed.all (fun (τ, z, ps, t) =>
    ps.all (·.varsIn (· == z)) && t.scoped 0 && typeOf P (paramCtx []) [] t == some τ &&
    known.any ((definedLaw τ t).sequent.beq ·) && ps.all fun p => known.any ((witnessLaw z p t).sequent.beq ·)) &&
  M.sorts.all fun (d, _) =>
    M.carrier d ||
    match P.datatypes[d]? with
    | some D => D.ctors.all (·.fields.all (M.handedPred · |>.isNone))
    | none => true

/-
what reading `G`'s instance under `M` needs:
- `G` and its assumptions well formed, the program checkable
- each handed sort with a handed value, and held by no datatype over carriers
- each carrier's datatype `first | next(itself)` and its instance sort inhabited, each datatype over
  carriers standing for one with the same constructors at the instance sorts, every other datatype's
  fields plain
- each function the map names corresponding to its image (`corrOk`)
- `stated` the instance of `G`
- each assumption's instance known, and the assumption with what it reaches comparing no carrier
- the axioms reaching no answer of a carrier
-/
def instCheck (P : Program) (axioms : List Law) (known : List Sequent) (G : Law) (M : InstMap)
    (stated : Law) : Bool :=
  let fuel := P.functions.length + 1
  let assumed := G.assumptions
  let strict := reachFrom P fuel (assumed.flatMap fun A => A.terms.flatMap Term.calls')
  let byAxioms := reachFrom P fuel (axioms.flatMap fun A => A.terms.flatMap Term.calls')
  P.wellTyped && G.wellFormed P && assumed.all (Law.wellFormed P) && dataOk P M && handedOk P M known &&
  domainsOk P M && M.fns.all (fun (g, g') => corrOk P M known g g') &&
  (match G.inst M with
   | some L => L.sameStatement stated
   | none => false) &&
  assumed.all (fun A =>
    A.terms.all (Term.eqFree M strict) &&
    match A.instAssumed M P with
    | some A' => known.any (A'.sequent.beq ·)
    | none => false) &&
  closedIn P strict (Term.eqFree M strict) &&
  axioms.all (fun A => A.terms.all (Term.callsIn byAxioms)) &&
  closedIn P byAxioms (Term.callsIn byAxioms) &&
  byAxioms.all (fun g => !M.answer P g && (M.partOf g).isNone)

end EchoKernel
