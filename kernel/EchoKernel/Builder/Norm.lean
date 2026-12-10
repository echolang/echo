import EchoKernel.Logic.Check
import EchoKernel.Builder.Linear

/-
an untrusted certificate builder: symbolic evaluation that writes down why each step holds. nothing
in the soundness proof imports this file. what it produces is checked like any other certificate,
so a bug here costs a proof, never a wrong `proven`
-/

namespace EchoKernel.Builder
open EchoKernel

-- `same lhs rhs`, with the derivation that shows it
structure Rule where
  lhs : Term
  rhs : Term
  proof : Deriv

-- what learning one hypothesis added: positions in rules and facts, in known counted from the oldest
structure Learned where
  hyp : Nat
  rules : Nat × Nat
  facts : Nat × Nat
  known : Nat × Nat

structure Kit where
  P : Program
  rules : List Rule := []
  -- terms known to be defined, with the derivation that shows it
  known : List (Term × Deriv) := []
  hole : Nat := 1000000
  fuel : Nat := 10000
  -- the sequent's variables, and the hypotheses that are truths, for the bit-vector fallback
  vars : List (Nat × Ty) := []
  truths : List (Nat × Term) := []
  -- every truth learned, as it normalized, with the derivation that shows it
  facts : List (Term × Deriv) := []
  -- an LRAT certificate that a formula is unsatisfiable, from wherever the builder gets one
  oracle : Std.Tactic.BVDecide.BVLogicalExpr → Option String := fun _ => none
  -- a function shown total, and the index of the lemma `f(params) == f(params)` that says so
  totals : List (Nat × Nat) := []
  -- the same lemma with premises, an induction hypothesis: the function, its index and the lemma
  guarded : List (Nat × Nat × Sequent) := []
  -- how deep normalizing may nest: a rule that grows its own left side stops here
  budget : Nat := 64
  -- unfold a call even where its body is stuck, so bit-blasting sees through it
  eager : Bool := false
  -- what each hypothesis added, so one can be set aside
  learned : List Learned := []
  -- the arguments of the call being unfolded, already normal
  normal : List Term := []

def tyOf : Term → Ty
  | .var _ ty | .field _ _ ty | .int ty _ | .app _ ty _ | .match ty _ _ | .un _ ty _ _
  | .bin _ ty _ _ _ | .stop ty => ty
  | .bool _ => .bool
  | .ctor d _ _ => .data d
  | .ite _ t _ => tyOf t

partial def valueTerm (P : Program) : Value → Ty → Option Term
  | .bool b, _ => some (.bool b)
  | .int n, ty@(.int ..) => some (.int ty n)
  | .data c vs, .data d => do
    let tys ← P.ctorFields? d c
    let args ← (vs.zip tys).mapM fun (v, ty) => valueTerm P v ty
    if args.length = vs.length then some (.ctor d c args) else none
  | _, _ => none

-- same (T[a]) (T[b]) from same a b, through a template with a hole
def congr (z : Nat) (template a b : Term) (dab : Deriv) : Deriv :=
  let tb := template.subst (single z b)
  .rewrite z (.same template tb) dab (.refl tb)

def chain : Deriv → Option Deriv → Deriv
  | d, none => d
  | d, some e => .trans d e

-- the children a strict evaluation reaches first, with a way to put one back
def children (eager : Bool) : Term → List Term
  | .ctor _ _ args | .app _ _ args => args
  | .match _ s _ => [s]
  -- a branch not yet taken is normalized only when unfolding eagerly
  | .ite c a b => if eager then [c, a, b] else [c]
  | .un _ _ _ a => [a]
  | .bin _ _ _ a b => [a, b]
  | _ => []

def withChild (t : Term) (i : Nat) (s : Term) : Term :=
  match t with
  | .ctor d c args => .ctor d c (args.set i s)
  | .app f ty args => .app f ty (args.set i s)
  | .match ty _ arms => .match ty s arms
  | .ite c a b => if i = 0 then .ite s a b else if i = 1 then .ite c s b else .ite c a s
  | .un op ty aty _ => .un op ty aty s
  | .bin op ty aty a b => if i = 0 then .bin op ty aty s b else .bin op ty aty a s
  | t => t

@[never_extract] unsafe def spendImpl (_ : Term) : Bool :=
  unsafeBaseIO (takeSteps 1)

-- one step of normalizing: false once the law's steps are spent. takes the term so no step is shared.
-- its own opaque: as a `def` over `spendMany` it stopped counting, and searches ran to the deadline
@[never_extract, implemented_by spendImpl]
opaque spend (t : Term) : Bool

-- does a body call this function anywhere
partial def _root_.EchoKernel.Term.mentions (fn : Nat) : Term → Bool
  | .app f _ args => f == fn || args.any (Term.mentions fn)
  | .ctor _ _ args => args.any (Term.mentions fn)
  | .match _ s arms => s.mentions fn || arms.any (Term.mentions fn)
  | .ite c t e => c.mentions fn || t.mentions fn || e.mentions fn
  | .un _ _ _ a => a.mentions fn
  | .bin _ _ _ a b => a.mentions fn || b.mentions fn
  | _ => false

-- the integer subterms bit-blasting cannot read, outermost: a call, a match, a field, an integer `if`
partial def bvAtomsOf : Term → List Term
  | .var .. | .int .. | .bool _ => []
  | .un _ _ _ a => bvAtomsOf a
  | .bin _ _ _ a b => bvAtomsOf a ++ bvAtomsOf b
  | t@(.ite c a b) =>
    if tyOf a == .bool then bvAtomsOf c ++ bvAtomsOf a ++ bvAtomsOf b
    else match tyOf t with
      | .int w _ => if w ≤ 64 && t.scoped 0 then [t] else []
      | _ => []
  | t =>
    match tyOf t with
    | .int w _ => if w ≤ 64 && t.scoped 0 then [t] else []
    | _ => []

-- the integer subterms a linear reading cannot take apart, outermost
partial def linAtomsOf : Term → List Term
  | .var .. | .int .. | .bool _ => []
  | .un .not _ _ a => linAtomsOf a
  | t@(.un .neg (.int ..) _ a) => if tyOf t matches .int _ false then linAtomsOf a else []
  | t@(.bin op ty _ a b) =>
    match op with
    | .le | .lt | .eq => if ty == .bool then linAtomsOf a ++ linAtomsOf b else []
    | .add | .sub => linAtomsOf a ++ linAtomsOf b
    | .mul =>
      match a, b with
      | .int .., _ => linAtomsOf b
      | _, .int .. => linAtomsOf a
      | _, _ => atom t
    | _ => atom t
  | t => atom t
where
  atom (t : Term) : List Term :=
    match tyOf t with
    | .int w false => if w ≤ 64 && t.scoped 0 then [t] else []
    | _ => []

-- each atom replaced by its variable, wherever `bvAtomsOf` found it
partial def abstractAtoms (atoms : List (Term × Nat)) (t : Term) : Term :=
  match atoms.find? (·.1.beq t) with
  | some (_, z) => .var z (tyOf t)
  | none =>
    match t with
    | .un op ty aty a => .un op ty aty (abstractAtoms atoms a)
    | .bin op ty aty a b => .bin op ty aty (abstractAtoms atoms a) (abstractAtoms atoms b)
    | .ite c a b => .ite (abstractAtoms atoms c) (abstractAtoms atoms a) (abstractAtoms atoms b)
    | t => t

def dedupTerms (ts : List Term) : List Term :=
  ts.foldl (fun acc t => if acc.any (·.beq t) then acc else acc ++ [t]) []

-- the operand positions a strict evaluation of `t` takes to reach `target`
partial def strictPath (target t : Term) : Option (List Nat) :=
  if t.beq target then some [] else
  (List.range 16).findSome? fun i => do
    let s ← t.strictArg i
    let rest ← strictPath target s
    some (i :: rest)

-- `a && b` is no stuck place: learned, it is each of its sides
partial def headStuck : Term → Bool
  | .match _ s _ => !(s matches .ctor ..)
  | .ite c _ e => !(c matches .bool _) && !(e matches .bool false)
  | _ => false

-- a body that takes apart an argument no constructor built: unfolding it is stuck at once
def takesApartUnbuilt (F : Function) (body : Term) (args : List Term) : Bool :=
  match body with
  | .match _ (.var p _) _ => match ((namesOf F.params).zip args).lookup p with
    | some a => !(a matches .ctor ..)
    | none => false
  | _ => false

-- does `s` occur in `t`
partial def _root_.EchoKernel.Term.occursIn (s t : Term) : Bool :=
  s.beq t || match t with
    | .ctor _ _ args | .app _ _ args => args.any s.occursIn
    | .match _ x arms => s.occursIn x || arms.any s.occursIn
    | .ite c a b => s.occursIn c || s.occursIn a || s.occursIn b
    | .un _ _ _ a => s.occursIn a
    | .bin _ _ _ a b => s.occursIn a || s.occursIn b
    | _ => false

def Kit.learnOne (K : Kit) (p : Term) (d : Deriv) : Kit :=
  let K := { K with normal := [], known := (p, .definedOfSame d (.leaf (.bool true))) :: K.known, facts := K.facts ++ [(p, d)] }
  match p with
  | .bin .eq _ _ a b =>
    let dp := Deriv.definedOfSame d (.leaf (.bool true))
    { K with
      -- toward the side the other holds: the other way rewrites without end
      rules := if a.beq b then K.rules
        else if a.occursIn b then K.rules ++ [⟨b, a, .symm (.eqTrue d)⟩]
        else K.rules ++ [⟨a, b, .eqTrue d⟩]
      known := (a, .strict dp 0) :: (b, .strict dp 1) :: K.known }
  | _ => { K with rules := K.rules ++ [⟨p, .bool true, d⟩] }

mutual
  partial def Kit.defined? (K : Kit) (t : Term) : Option Deriv :=
    K.definedDirectly t <|> K.definedInFact t

  -- a term a known-defined one evaluates on its way: a field of a call a fact reads
  partial def Kit.definedInFact (K : Kit) (t : Term) : Option Deriv :=
    if t.isLeaf then none else
    K.known.findSome? fun (p, d) =>
      if p.beq t then none else
      (strictPath t p).map fun path => path.foldl (fun d i => Deriv.strict d i) d

  partial def Kit.definedDirectly (K : Kit) (t : Term) : Option Deriv :=
    match K.known.find? (·.1.beq t) with
    | some (_, d) => some d
    | none =>
      if t.isLeaf then some (.leaf t)
      else match t with
        | .ctor d c args => do
          let ds ← args.mapM K.defined?
          some (.ctorDefined d c args ds)
        | .bin .. | .un .. => do
          let gs ← t.opGuards
          let ds ← t.operands.mapM K.defined?
          let hs ← gs.mapM K.prove
          some (.opDefined t ds hs)
        | .ite c a b => do
          let dc ← K.defined? c
          let da ← K.defined? a
          let db ← K.defined? b
          some (.iteDefined c a b dc da db)
        | .app fn _ args =>
          match K.totals.lookup fn with
          | some k => do
            let ds ← args.mapM K.defined?
            some (.strict (.definedOfSame (.lemma k args ds []) (.leaf (.bool true))) 0)
          | none =>
            -- a lemma or an induction hypothesis about it, where its premises hold at these arguments.
            -- a premise may need the same call defined again, so each level spends from a small budget
            let viaHypothesis : Option Deriv := (K.guarded.filter (·.1 == fn)).findSome? fun (_, k, L) => do
              if K.budget == 0 then none
              let ds ← args.mapM K.defined?
              let σ := substOfList (namesOf L.vars) args
              let K' := { K with guarded := K.guarded.filter (·.1 != fn), budget := K.budget - 1 }
              let prems ← L.hyps.mapM fun h => match h.subst σ with
                | .same p (.bool true) => K'.prove p
                | _ => none
              let claim ← match L.goal.subst σ with
                | .same p (.bool true) => some p
                | _ => none
              -- the call is reached by a strict evaluation of the claim, which has a value
              let path ← strictPath t claim
              some (path.foldl (fun d i => Deriv.strict d i) (.definedOfSame (.lemma k args ds prems) (.leaf (.bool true))))
            match viaHypothesis with
            | some d => some d
            | none => K.definedByNorm t
        -- a field of a value whose datatype has one constructor
        | .match _ s [.field 0 i _] =>
          let single := match tyOf s with
            | .data D => (K.P.datatypes[D]?).map (fun (D : Datatype) => D.ctors.length) == some 1
            | _ => false
          if single then ((K.defined? s).map (fun d => Deriv.fieldDefined d i)) <|> K.definedByNorm t
          else K.definedByNorm t
        -- a match whose arms read no field: one arm per constructor, each defined
        | .match ty s arms =>
          let viaArms : Option Deriv := do
            let D ← match tyOf s with
              | .data D => some D
              | _ => none
            if !(arms.all (·.scoped 0)) || (K.P.datatypes[D]?).map (·.ctors.length) != some arms.length then none
            let ds ← K.defined? s
            let das ← arms.mapM K.defined?
            some (.matchDefined ty s arms ds das)
          viaArms <|> K.definedByValue t
        | _ => K.definedByValue t

  -- a closed term by computing it, any other by what it normalizes to
  partial def Kit.definedByValue (K : Kit) (t : Term) : Option Deriv :=
    if closedTerm t then
      match evalTerm K.P K.fuel emptyEnv [] t with
      | some _ => some (.computeDefined t K.fuel)
      | none => K.definedByNorm t
    else K.definedByNorm t

  -- defined because what it normalizes to is
  partial def Kit.definedByNorm (K : Kit) (t : Term) : Option Deriv :=
    if K.budget == 0 then none else
    -- shallow: a normal form's calls are tried again on every level, so a deep one repeats the work below it
    let K := { K with budget := min (K.budget - 1) 16 }
    match K.norm t with
    | (t', some d) => if t'.beq t then none else (K.defined? t').map (.definedOfSame d)
    | (_, none) => none

  -- truth of a boolean term: normalize it to `true`, or to `x == x` with x known to be defined
  partial def Kit.prove (K : Kit) (t : Term) : Option Deriv :=
    let (t', d) := K.norm t
    let d := d.getD (.refl t)
    match t' with
    | .bool true => some d
    | .bin .eq ty aty x y =>
      if x.beq y then
        match K.defined? x with
        | some dx => some (.trans d (.eqRefl ty aty dx))
        | none => ((K.linProveAtoms t') <|> (K.bvProve t') <|> (K.bvProveAtoms t')).map (.trans d)
      else
        match K.ringProve ty aty x y with
        | some r => some (.trans d r)
        | none => ((K.congrProve ty aty x y) <|> (K.linProveAtoms t') <|> (K.bvProve t') <|> (K.bvProveAtoms t')).map (.trans d)
    -- a remainder below its positive divisor, without bit-blasting a division
    | .bin .lt .bool aty (.bin .rem ty aty' a b) b' =>
      let r := Term.bin .rem ty aty' a b
      let viaRule : Option Deriv := do
        if !(b.beq b' && ty == aty && aty' == aty) then none
        let dd ← K.defined? r
        let dp ← K.prove (.bin .lt .bool aty (.int aty 0) b)
        some (.trans d (.remBelow r dd dp))
      match viaRule with
      | some p => some p
      | none => ((K.linProveAtoms t') <|> (K.bvProve t') <|> (K.bvProveAtoms t')).map (.trans d)
    -- `c && a` side by side, `a` with `c` known: it may only have a value where `c` holds
    | .ite c a (.bool false) =>
      let bySides : Option Deriv := do
        let dc ← K.prove c
        -- learned as a hypothesis is, so an equation rewrites its side rather than only itself
        let da ← (K.learnOne c dc).prove a
        some (.trans d (.trans (.iteTrue c a (.bool false) dc) da))
      bySides <|> ((K.linProveAtoms t') <|> (K.bvProve t') <|> (K.bvProveAtoms t')).map (.trans d)
    | _ => ((K.linProveAtoms t') <|> (K.bvProve t') <|> (K.bvProveAtoms t')).map (.trans d)

  -- `f(as) == f(bs)`, or two constructors, from each pair of arguments shown equal
  partial def Kit.congrProve (K : Kit) (ty aty : Ty) (x y : Term) : Option Deriv := do
    let (rebuild, as, bs) ← match x, y with
      | .app f r as, .app g _ bs =>
        if f == g && as.length == bs.length then some ((fun args => Term.app f r args), as, bs) else none
      | .ctor d c as, .ctor d' c' bs =>
        if d == d' && c == c' && as.length == bs.length then some ((fun args => Term.ctor d c args), as, bs) else none
      | _, _ => none
    let dy ← K.defined? y
    let z := K.hole
    -- `same x (rebuild cur)`, one differing argument at a time
    let (_, dSame) ← (as.zip bs).zipIdx.foldlM (fun (acc : List Term × Deriv) ((a, b), k) => do
      let (cur, dCur) := acc
      if a.beq b then return acc
      let dab ← K.prove (.bin .eq .bool (tyOf a) a b)
      let step := congr z (rebuild (cur.set k (.var z (tyOf a)))) a b (.eqTrue dab)
      return (cur.set k b, Deriv.trans dCur step)) (as, Deriv.refl x)
    some (.rewrite z (Atom.truth (.bin .eq ty aty (.var z aty) y)) dSame (.eqRefl ty aty dy))

  -- `x == y` when both sides have one polynomial normal form
  partial def Kit.ringProve (K : Kit) (ty aty : Ty) (x y : Term) : Option Deriv := do
    let w ← match aty with
      | .int w _ => some w
      | _ => none
    let Γ := paramCtx K.vars
    let e₁ ← ringExpr Γ w x
    let e₂ ← ringExpr Γ w y
    if e₁.toPoly != e₂.toPoly then none
    let dx ← K.defined? x
    let dy ← K.defined? y
    let template := Atom.truth (.bin .eq ty aty (.var K.hole aty) y)
    some (.rewrite K.hole template (.ring w x y dx dy) (.eqRefl ty aty dy))

  -- what normalizing could not close, from the hypotheses that are truths, by bit-blasting
  partial def Kit.bvProve (K : Kit) (t : Term) : Option Deriv := do
    let Γ := paramCtx K.vars
    let G ← bvForm K.P Γ t
    let usable := K.truths.filterMap fun (i, p) => (bvForm K.P Γ p).map (i, ·)
    let cert ← K.oracle (bvQuery K.P K.vars (usable.map (·.2)) G)
    let dd ← K.defined? t
    some (.bvDecide (usable.map (·.1)) t dd cert)

  -- the same with every defined closed integer subterm it cannot read taken as a fresh variable:
  -- the goal's own first, so the facts about other atoms do not grow the problem, then every one
  partial def Kit.bvProveAtoms (K : Kit) (t : Term) : Option Deriv :=
    let own := dedupTerms (bvAtomsOf t)
    let all := dedupTerms (own ++ K.facts.flatMap (fun (p, _) => bvAtomsOf p))
    K.bvProveOver t own <|> (if all.length == own.length then none else K.bvProveOver t all)

  -- the same atoms, the goal shown by linear arithmetic over integers: a certificate of a few numbers
  -- where bit-blasting an adder writes megabytes
  partial def Kit.linProveAtoms (K : Kit) (t : Term) : Option Deriv :=
    let own := dedupTerms (linAtomsOf t)
    let all := dedupTerms (own ++ K.facts.flatMap (fun (p, _) => linAtomsOf p))
    K.linProveOver t own <|> (if all.length == own.length then none else K.linProveOver t all)

  partial def Kit.linProveOver (K : Kit) (t : Term) (found : List Term) : Option Deriv := do
    let defined := found.filterMap fun a => (K.defined? a).map (a, ·)
    let zs := (List.range defined.length).map (K.hole + 1 + ·)
    let table := (defined.map (·.1)).zip zs
    let vars := K.vars ++ zs.zip (defined.map (tyOf ·.1))
    let Γ := paramCtx vars
    let xs := linVars vars
    let goal := abstractAtoms table t
    let _ ← match goal with
      | .bool false => some ()
      | g => (linCmp Γ xs g).map fun _ => ()
    let usable := K.facts.filterMap fun (p, d) =>
      let q := abstractAtoms table p
      if q matches .bool false then some (d, q) else (linCmp Γ xs q).map fun _ => (d, q)
    let cert ← linCertFor Γ xs (usable.map (·.2)) goal
    let dd ← K.defined? t
    some (.linAtoms (usable.map (·.1)) zs (defined.map (·.1)) (defined.map (·.2)) (usable.map (·.2)) goal dd cert)

  partial def Kit.bvProveOver (K : Kit) (t : Term) (found : List Term) : Option Deriv := do
    let defined := found.filterMap fun a => (K.defined? a).map (a, ·)
    let zs := (List.range defined.length).map (K.hole + 1 + ·)
    let table := (defined.map (·.1)).zip zs
    let vars := K.vars ++ zs.zip (defined.map (tyOf ·.1))
    let Γ := paramCtx vars
    let G ← bvForm K.P Γ (abstractAtoms table t)
    let usable := K.facts.filterMap fun (p, d) =>
      let q := abstractAtoms table p
      (bvForm K.P Γ q).map fun f => (d, q, f)
    let cert ← K.oracle (bvQuery K.P vars (usable.map (·.2.2)) G)
    let dd ← K.defined? t
    some (.bvAtoms (usable.map (·.1)) zs (defined.map (·.1)) (defined.map (·.2)) (usable.map (·.2.1))
      (abstractAtoms table t) dd cert)

  -- t' and a derivation of `same t t'`
  partial def Kit.norm (K : Kit) (t : Term) : Term × Option Deriv :=
    if K.normal.any (·.beq t) then (t, none) else
    if K.budget == 0 || !spend t then (t, none) else
    let K := { K with budget := K.budget - 1 }
    let (t1, d1) := K.normChildren t 0 t none
    match K.step t1 with
    | some (t2, d2) =>
      let (t3, d3) := K.norm t2
      (t3, some (chainOpt (chainOpt d1 d2) d3))
    | none => (t1, d1)

  partial def Kit.normChildren (K : Kit) (t : Term) (i : Nat) (acc : Term) (d : Option Deriv) :
      Term × Option Deriv :=
    match (children K.eager acc)[i]? with
    | none => (acc, d)
    | some c =>
      let (c', dc) := K.norm c
      match dc with
      | none => K.normChildren t (i + 1) acc d
      | some dc =>
        let template := withChild acc i (.var K.hole (tyOf c))
        let next := withChild acc i c'
        K.normChildren t (i + 1) next (some (chainOpt d (congr K.hole template c c' dc)))

  partial def Kit.step (K : Kit) (t : Term) : Option (Term × Deriv) :=
    match K.rules.find? (·.lhs.beq t) with
    | some r => some (r.rhs, r.proof)
    | none =>
      if closedTerm t && !(t matches .bool _ | .int .. ) then
        match evalTerm K.P K.fuel emptyEnv [] t >>= fun v => valueTerm K.P v (tyOf t) with
        | some vt => if vt.beq t then none else some (vt, .compute t vt K.fuel)
        -- a recursive call the evaluator could not finish is not finished by unfolding it by hand
        | none =>
          match t with
          | .app fn _ _ => if ((K.P.functions[fn]?.bind (·.body)).map (·.mentions fn)).getD false then none else K.reduce t
          | _ => K.reduce t
      else K.reduce t

  partial def Kit.reduce (K : Kit) (t : Term) : Option (Term × Deriv) :=
    match t with
    | .app fn ty args => do
      let F ← K.P.functions[fn]?
      let body ← F.body
      if body.mentions fn && takesApartUnbuilt F body args then none
      let ds ← args.mapM K.defined?
      let unfolded := body.subst (substOfList (namesOf F.params) args)
      -- a recursive body is read as it stands: eagerly, its own calls would unfold without end
      let (res, dres) := { K with eager := K.eager && !body.mentions fn, normal := args }.norm unfolded
      -- unfold only where it gets somewhere
      -- eagerly only a function that does not call itself: a recursive one is for induction
      -- eagerly only a function that does not call itself: a recursive one is for induction
      if headStuck res && !(K.eager && !body.mentions fn) then none
      else some (res, chainOpt (some (.unfold fn ty args ds)) dres)
    | .match ty (.ctor d c args) arms => do
      let arm ← arms[c]?
      let ds ← args.mapM K.defined?
      some (arm.instField 0 args, .matchCtor ty d c args arms ds)
    | .ite (.bool true) a b => some (a, .iteTrue (.bool true) a b (.refl (.bool true)))
    | .ite (.bool false) a b => some (b, .iteFalse (.bool false) a b (.refl (.bool false)))
    -- adding or taking away nothing, as an index a lemma wrote as `k + 0` reads
    | .bin .add ty@(.int w _) _ x (.int _ 0) | .bin .sub ty@(.int w _) _ x (.int _ 0)
    | .bin .add ty@(.int w _) _ (.int _ 0) x => do
      let dt ← K.defined? t
      let dx ← K.defined? x
      -- by `ring` where it reads both sides, else by the linear rule, whose atoms may be any term
      match ringExpr (paramCtx K.vars) w t, ringExpr (paramCtx K.vars) w x with
      | some _, some _ => some (x, .ring w t x dt dx)
      | _, _ => (K.linProveAtoms (.bin .eq .bool ty t x)).map fun d => (x, .eqTrue d)
    -- a defined term is equal to itself
    | .bin .eq ty aty x y => do
      if !x.beq y then none
      let dx ← K.defined? x
      some (.bool true, .eqRefl ty aty dx)
    | _ => none

  partial def chainOpt : Option Deriv → Option Deriv → Deriv
    | none, none => .refl (.bool true)
    | some d, none => d
    | none, some e => e
    | some d, some e => .trans d e
end

-- `same t t'` as a derivation, `refl` when nothing moved
def Kit.normalize (K : Kit) (t : Term) : Term × Deriv :=
  let (t', d) := K.norm t
  (t', d.getD (.refl t))

mutual
-- learn from a truth: `a == b` gives the rewrite a ⟶ b, and both sides defined. `a && b` is also
-- each of its sides, so an equation inside one still rewrites and a bound still bit-blasts
partial def Kit.learn (K : Kit) (p : Term) (d : Deriv) : Kit :=
  let K := K.learnOne p d
  match p with
  | .ite a b (.bool false) => (K.learnSide a (.andElim d false)).learnSide b (.andElim d true)
  | _ => K

-- a side of a conjunction, normalized as a hypothesis is: inside an `if` whose condition is stuck the
-- branches were not
partial def Kit.learnSide (K : Kit) (p : Term) (d : Deriv) : Kit :=
  match K.norm p with
  | (p', some dn) => if p'.beq p then K.learn p d else K.learn p' (.trans (.symm dn) d)
  | (_, none) => K.learn p d
end

-- a hypothesis: `p == true` is learned and kept for the bit-vector fallback, `p == false` rewrites p
def Kit.hyp (K : Kit) (i : Nat) : Atom → Kit
  | .same p (.bool true) => { K.learn p (.hyp i) with truths := K.truths ++ [(i, p)] }
  | .same p (.bool false) =>
    -- and `!p` as a fact, which bit-blasting can read where the rule only rewrites
    let z := K.hole
    let negated := Deriv.rewrite z (Atom.truth (.un .not .bool .bool (.var z .bool))) (.hyp i)
      (.compute (.un .not .bool .bool (.bool false)) (.bool true) 10)
    { K with
      rules := K.rules ++ [⟨p, .bool false, .hyp i⟩]
      known := (p, .definedOfSame (.hyp i) (.leaf (.bool false))) :: K.known
      facts := K.facts ++ [(.un .not .bool .bool p, negated)] }
  | .defined t => { K with known := (t, .hyp i) :: K.known }
  | _ => K

-- `after`, learned from `before` by learning hypothesis `i`, with a record of what that added
def Kit.recordLearned (before after : Kit) (i : Nat) : Kit :=
  { after with learned := after.learned ++ [⟨i, (before.rules.length, after.rules.length),
      (before.facts.length, after.facts.length), (before.known.length, after.known.length)⟩] }

-- the items of `xs` whose position is in none of the spans
def outsideSpans {α : Type} (spans : List (Nat × Nat)) (position : Nat → Nat) (xs : List α) : List α :=
  (xs.zipIdx.filter fun (_, j) => !spans.any fun (lo, hi) => lo ≤ position j && position j < hi).map (·.1)

-- the kit with what hypothesis `i` added set aside; what the others learned through it stays
def Kit.without (K : Kit) (i : Nat) : Kit :=
  let mine := K.learned.filter (·.hyp == i)
  let n := K.known.length
  { K with
    rules := outsideSpans (mine.map (·.rules)) id K.rules
    facts := outsideSpans (mine.map (·.facts)) id K.facts
    known := outsideSpans (mine.map (·.known)) (fun j => n - 1 - j) K.known
    truths := K.truths.filter (·.1 != i)
    learned := K.learned.filter (·.hyp != i) }

-- apply a law or local lemma whose hypotheses are all premises of the form `p == true`
def Kit.useLemma (K : Kit) (k : Nat) (L : Sequent) (args : List Term) (prems : List Deriv := []) : Kit :=
  match args.mapM K.defined?, L.goal with
  | some ds, .same p (.bool true) =>
    K.learn (p.subst (substOfList (namesOf L.vars) args)) (.lemma k args ds prems)
  | _, _ => K

end EchoKernel.Builder
