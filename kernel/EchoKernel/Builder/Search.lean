import EchoKernel.Builder.Norm
import EchoKernel.Builder.Sat
import EchoKernel.Wire

/-
the untrusted half of `echo-checker`: turns a law and the hint echoc read off its proof body into a
certificate. it splits where evaluation is stuck, uses an induction hypothesis wherever its premises
are shown, and closes a branch by normalizing, by `ring` or by bit-blasting. nothing it does is
trusted: what it returns is checked
-/

namespace EchoKernel.Builder
open EchoKernel EchoKernel.Wire

structure Scope where
  P : Program
  -- what `lemma k` indexes before the local lemmas
  known : List Sequent
  totals : List (Nat × Nat) := []
  guarded : List (Nat × Nat × Sequent) := []
  -- a problem's axiom or law index, by its index in `known`
  index : List (Nat × Nat) := []
  -- how many case splits one branch may take
  depth : Nat := 8

-- a lemma of the proof's context, and the field of the split it speaks about
structure Local where
  seq : Sequent
  field : Option Nat := none
  -- the hypothesis of an induction on a measure
  measure : Bool := false

mutual
  def _root_.EchoKernel.Term.maxVar : Term → Nat
    | .var i _ => i
    | .ctor _ _ args | .app _ _ args => Term.maxVarList args
    | .match _ s arms => max s.maxVar (Term.maxVarList arms)
    | .ite c t e => max c.maxVar (max t.maxVar e.maxVar)
    | .un _ _ _ a => a.maxVar
    | .bin _ _ _ a b => max a.maxVar b.maxVar
    | _ => 0

  def _root_.EchoKernel.Term.maxVarList : List Term → Nat
    | [] => 0
    | t :: ts => max t.maxVar (Term.maxVarList ts)
end

def _root_.EchoKernel.Atom.maxVar : Atom → Nat
  | .defined t => t.maxVar
  | .same t u => max t.maxVar u.maxVar

def _root_.EchoKernel.Sequent.maxVar (s : Sequent) : Nat :=
  (s.vars.map (·.1) ++ s.atoms.map Atom.maxVar).foldr max 0

-- a variable id no sequent or lemma in sight uses
def nextVar (s : Sequent) (locals : List Local) : Nat :=
  (s.maxVar :: locals.map (·.seq.maxVar)).foldr max 0 + 1

def lemmas (E : Scope) (locals : List Local) : List Sequent := E.known ++ locals.map (·.seq)

-- a hypothesis is learned as it normalizes under the ones before it
def learnHyp (K : Kit) (h : Atom) (i : Nat) : Kit :=
  match h with
  | .same p (.bool true) =>
    match K.norm p with
    | (p', some d) =>
      if p'.beq p then K.hyp i h else
      { K.learn p' (.trans (.symm d) (.hyp i)) with truths := K.truths ++ [(i, p)] }
    | (_, none) => K.hyp i h
  | _ => K.hyp i h

def kitWithout (E : Scope) (s : Sequent) (skip : Option Nat) (eager : Bool := false) : Kit :=
  let K := s.hyps.zipIdx.foldl (fun K (h, i) => if skip == some i then K else learnHyp K h i)
    { P := E.P, vars := s.vars, oracle := satOracle, totals := E.totals, guarded := E.guarded, eager }
  -- an `if` learned before a later hypothesis decided its condition is learned again under all of them
  s.hyps.zipIdx.foldl (fun K (h, i) =>
    if skip == some i then K else
    match h with
    | .same p@(.ite ..) (.bool true) =>
      match K.norm p with
      | (p', some d) => if K.facts.any (·.1.beq p') then K else K.learn p' (.trans (.symm d) (.hyp i))
      | (_, none) => K
    | _ => K) K

def kitOf (E : Scope) (s : Sequent) : Kit := kitWithout E s none

def _root_.EchoKernel.Sequent.addHyp (s : Sequent) (a : Atom) : Sequent := { s with hyps := s.hyps ++ [a] }

-- `same p false` read as the truth `!p`, which the bit-vector rule can use
def negatedTruths (s : Sequent) : Sequent × (Proof → Proof) :=
  s.hyps.zipIdx.foldl (fun (s, wrap) (h, i) =>
    match h with
    | .same p (.bool false) =>
      if s.hyps.any (·.beq (Atom.truth (.un .not .bool .bool p))) then (s, wrap) else
      let z := s.maxVar + 1
      let template := Atom.truth (.un .not .bool .bool (.var z .bool))
      let d := Deriv.rewrite z template (.hyp i) (.compute (.un .not .bool .bool (.bool false)) (.bool true) 10)
      let a := Atom.truth (.un .not .bool .bool p)
      (s.addHyp a, fun p => wrap (.cut a d p))
    | _ => (s, wrap)) (s, id)

-- `same false true`: a hypothesis the others make false, or hypotheses bit-blasting refutes
def contradiction (E : Scope) (s : Sequent) (K : Kit) : Option Deriv :=
  match s.hyps.zipIdx.findSome? (fun (h, i) =>
      match h with
      | .same p (.bool true) =>
        match (kitWithout E s (some i)).norm p with
        | (.bool false, some d) => some (Deriv.trans (.symm d) (.hyp i))
        | _ => none
      | _ => none) with
  | some d => some d
  | none => K.bvProve (.bool false) <|> K.bvProveAtoms (.bool false)

-- `same p true` from `same false true`: whatever follows from a contradiction
def exFalso (E : Scope) (s : Sequent) (K : Kit) (p : Term) : Option Deriv := do
  let dFalse ← contradiction E s K
  let z := K.hole
  let template := Atom.same (.ite (.var z .bool) (.bool true) p) (.bool true)
  let whenTrue := Deriv.iteTrue (.bool true) (.bool true) p (.refl (.bool true))
  let whenFalse := Deriv.rewrite z template dFalse whenTrue
  some (.trans (.symm (.iteFalse (.bool false) (.bool true) p (.refl (.bool false)))) whenFalse)

def close (E : Scope) (s : Sequent) (K : Kit) : Atom → Option Deriv
  | .same p (.bool true) =>
    match K.prove p with
    | some d => some d
    | none => exFalso E s K p
  | .defined t => K.defined? t
  | _ => none

inductive Cut where
  | bool (c : Term)
  | data (x : Nat)

-- where evaluation is stuck, in the order a strict evaluation reaches it
partial def candidates (K : Kit) (vars : List (Nat × Ty)) (depth : Nat) (t : Term) : List Cut :=
  match t with
  | .ite c a b =>
    let here := if c matches .bool _ then [] else if c.scoped 0 then [Cut.bool c] else []
    candidates K vars depth c ++ here ++ candidates K vars depth a ++ candidates K vars depth b
  | .match _ s _ =>
    match s with
    | .var x (.data _) => if vars.any (·.1 == x) then [Cut.data x] else []
    | _ => candidates K vars depth s
  | .app fn _ args =>
    let inner := args.flatMap (candidates K vars depth)
    match K.P.functions[fn]? with
    | some F =>
      match F.body with
      | some body =>
        if depth == 0 then inner else
        inner ++ candidates K vars (depth - 1) ({ K with eager := true }.norm (body.subst (substOfList (namesOf F.params) args))).1
      | none => inner
    | none => inner
  | .ctor _ _ args => args.flatMap (candidates K vars depth)
  | .un _ _ _ a => candidates K vars depth a
  | .bin op _ aty a b =>
    -- two values of a datatype compared: splitting a variable of it decides the comparison
    let here := match op, aty, a, b with
      | .eq, .data _, .var x _, _ | .eq, .data _, _, .var x _ => if vars.any (·.1 == x) then [Cut.data x] else []
      | _, _, _, _ => []
    candidates K vars depth a ++ candidates K vars depth b ++ here
  | _ => []

def goalTerm : Atom → Term
  | .same p _ => p
  | .defined t => t

-- the conditions of every `if` in a term that chooses a value rather than a truth, innermost first:
-- an outer condition over an inner `if` decides nothing until the inner one is
partial def valueConds : Term → List Term
  | .ite c a b => valueConds c ++ valueConds a ++ valueConds b ++ (if tyOf a == .bool then [] else [c])
  | .ctor _ _ args | .app _ _ args => args.flatMap valueConds
  | .match _ s _ => valueConds s
  | .un _ _ _ a => valueConds a
  | .bin _ _ _ a b => valueConds a ++ valueConds b
  | _ => []

-- a fresh name per field of every constructor of the split variable's datatype
def freshFields (P : Program) (d : Nat) (start : Nat) : List (List Nat) :=
  match P.datatypes[d]? with
  | some D =>
    (D.ctors.foldl (fun (acc, n) C =>
      (acc ++ [(List.range C.fields.length).map (n + ·)], n + C.fields.length)) ([], start)).1
  | none => []

-- each case of a split on x, with the lemmas the kernel gives it: what `checkCases` will check
def splitCases (E : Scope) (locals : List Local) (s : Sequent) (x : Nat) (gen : List Nat) (fresh : List (List Nat)) :
    Option (List (Sequent × List Local × Term)) := do
  let d ← match s.vars.lookup x with
    | some (.data d) => some d
    | _ => none
  let D ← E.P.datatypes[d]?
  let bad := fun i => i == x || gen.contains i || fresh.flatten.contains i
  let kept := locals.filter (·.seq.untouched bad)
  (D.ctors.zip fresh).zipIdx.mapM fun ((C, names), c) => do
    let (caseSeq, ihs) := splitCase s x d c gen names C.fields
    let ihFields := (names.zip C.fields).filterMap fun (n, ty) => if ty = .data d then some n else none
    some (caseSeq, kept ++ (ihs.zip ihFields).map (fun (L, n) => { seq := L, field := some n }),
      Term.ctor d c (fieldVars names C.fields))

-- the measure an induction is on, read as unsigned
def unsignedMeasure (m : Term) : Option (Term × Ty) :=
  match tyOf m with
  | ty@(.int _ false) => some (m, ty)
  | ty@(.int w true) => some (.un .cast (.int w false) ty m, .int w false)
  | _ => none

-- an induction on `m`: what its body owes, the lemmas it gets, and how to wrap the body's proof. `fn`
-- is a function whose calls the hypothesis makes defined, for a totality lemma
def induction (E : Scope) (locals : List Local) (s : Sequent) (m : Term) (gen : List Nat) (fn : Option Nat) :
    Option (Scope × Sequent × List Local × (Proof → Proof)) := do
  let (m, τ) ← unsignedMeasure m
  let d ← (kitOf E s).defined? m
  let k := nextVar s locals
  let kept := locals.filter (·.seq.untouched (fun i => i == k || gen.contains i))
  let ih := inductHyp s m k τ gen
  let E' := match fn with
    | some f => { E with guarded := E.guarded ++ [(f, E.known.length + kept.length, ih)] }
    | none => E
  some (E', inductBody s m k τ, kept ++ [{ seq := ih, measure := true }], fun body => .induct m k gen d body)

-- an induction hypothesis with no variables of its own, used where its premises are shown
def useLocals (E : Scope) (locals : List Local) (s : Sequent) : Sequent × (Proof → Proof) :=
  locals.zipIdx.foldl (fun (s, wrap) (L, j) =>
    if !L.seq.vars.isEmpty || s.hyps.any (·.beq L.seq.goal) then (s, wrap) else
    let K := kitOf E s
    match L.seq.hyps.mapM (fun h => match h with
      | .same p (.bool true) => K.prove p
      | _ => none) with
    | some prems =>
      let d := Deriv.lemma (E.known.length + j) [] [] prems
      (s.addHyp L.seq.goal, fun p => wrap (.cut L.seq.goal d p))
    | none => (s, wrap)) (s, id)

-- every call of `fns` in a term, outermost first
partial def appsOf (fns : List Nat) : Term → List Term
  | t@(.app f _ args) => (if fns.contains f then [t] else []) ++ args.flatMap (appsOf fns)
  | .ctor _ _ args => args.flatMap (appsOf fns)
  | .match _ s arms => appsOf fns s ++ arms.flatMap (appsOf fns)
  | .ite c a b => appsOf fns c ++ appsOf fns a ++ appsOf fns b
  | .un _ _ _ a => appsOf fns a
  | .bin _ _ _ a b => appsOf fns a ++ appsOf fns b
  | _ => []

-- `f(params) == f(params)` says only that f is defined, which `defined?` already reads
def _root_.EchoKernel.Sequent.isTotality (L : Sequent) : Bool :=
  match L.goal with
  | .same (.bin .eq _ _ x y) (.bool true) => x.beq y
  | _ => false

-- the claim of a lemma about a function, a loop's or an induction hypothesis, at each call of it in
-- sight where its premises hold: what the call is known to answer
def useGuarded (E : Scope) (s : Sequent) : Sequent × (Proof → Proof) :=
  let lemmas := E.guarded.filter fun (_, _, L) => !L.isTotality
  if lemmas.isEmpty then (s, id) else
  let K := { kitOf E s with eager := true }
  let terms := (K.norm (goalTerm s.goal)).1 :: K.truths.map (fun (_, p) => (K.norm p).1)
  let calls := dedupTerms (terms.flatMap (appsOf (lemmas.map (·.1))))
  calls.foldl (fun (s, wrap) call =>
    match call with
    | .app fn _ args =>
      (lemmas.filter (·.1 == fn)).foldl (fun (s, wrap) (_, k, L) =>
        let σ := substOfList (namesOf L.vars) args
        let a := L.goal.subst σ
        if s.hyps.any (·.beq a) then (s, wrap) else
        let K := kitOf E s
        let found : Option (List Deriv × List Deriv × List Nat) := do
          let ds ← args.mapM K.defined?
          let prems ← L.hyps.mapM fun h => match h.subst σ with
            | .same p (.bool true) => K.prove p
            | _ => none
          let claim ← match a with
            | .same p (.bool true) => some p
            | _ => none
          let path ← strictPath call claim
          some (ds, prems, path)
        match found with
        | some (ds, prems, path) =>
          -- the call is defined as a hypothesis of its own, ahead of the claim, so learning the claim
          -- and every later use of the call refer to it rather than proving it again
          let lemma := Deriv.lemma k args ds prems
          let defined := Atom.defined call
          let dDef := path.foldl (fun d j => Deriv.strict d j) (.definedOfSame lemma (.leaf (.bool true)))
          ((s.addHyp defined).addHyp a, fun p => wrap (.cut defined dDef (.cut a lemma p)))
        | none => (s, wrap)) (s, wrap)
    | _ => (s, wrap)) (s, id)

-- every truth with its calls unfolded, for bit-blasting, then the goal the same way
def eagerly (E : Scope) (s : Sequent) : Option Proof :=
  let (s', wrap) := s.hyps.zipIdx.foldl (fun (acc : Sequent × (Proof → Proof)) (h, i) =>
    let (t, w) := acc
    match h with
    | .same p (.bool true) =>
      -- under the others: under its own rule it is only `true`
      match (kitWithout E s (some i) true).norm p with
      | (p', some d) =>
        if p'.beq p then acc else
        let a := Atom.truth p'
        (t.addHyp a, fun q => w (.cut a (.trans (.symm d) (.hyp i)) q))
      | _ => acc
    | _ => acc) (s, id)
  let K' := kitWithout E s' none true
  (close E s' K' s'.goal).map fun d => wrap (.close d)

-- close a sequent, splitting where it is stuck. `budget` is how many sequents the whole search may
-- visit, threaded through every branch: depth alone lets a tree double at each level
partial def solveIn (E : Scope) (locals : List Local) (s : Sequent) (depth : Nat) (budget : Nat)
    (frozen : List Nat := []) : Option Proof × Nat :=
  if budget == 0 then (none, 0) else
  let budget := budget - 1
  let (s, wrapNeg) := negatedTruths s
  let (s, wrapIH) := useLocals E locals s
  let (s, wrapG) := useGuarded E s
  let wrap := fun p => wrapNeg (wrapIH (wrapG p))
  let K := kitOf E s
  match close E s K s.goal with
  | some d => (some (wrap (.close d)), budget)
  | none =>
  match eagerly E s with
  | some p => (some (wrap p), budget)
  | none =>
    if depth == 0 then (none, budget) else
    let goal := (K.norm (goalTerm s.goal)).1
    -- the goal's stuck places first, then the hypotheses'
    let cuts := candidates K s.vars 3 goal ++ K.truths.flatMap (fun (i, p) => candidates K s.vars 3 ((kitWithout E s (some i)).norm p).1)
    -- the first place a split can be made, and no other: backtracking over every candidate is
    -- exponential in the depth. a variable of a datatype first: once every one is a constructor,
    -- bit-blasting reads the tests
    -- a field of a recursive case is what an induction hypothesis speaks about: splitting it again
    -- only nests the terms deeper
    let cuts := cuts.filter fun c => match c with
      | .data x => !frozen.contains x
      | .bool _ => true
    let datas := cuts.filter fun c => c matches .data _
    let splittable := datas.filterMap fun c => match c with
      | .data x => some x
      | .bool _ => none
    -- an integer `if` is an atom bit-blasting cannot see into, so its condition goes first, unless
    -- splitting a datatype it reads decides it: then every case computes
    let blocking := (valueConds ({ K with eager := true }.norm goal).1).filterMap fun c =>
      if c matches .bool _ then none
      else if c.scoped 0 && c.varsIn (fun i => !splittable.contains i) then some (Cut.bool c)
      else none
    let cuts := blocking ++ datas ++ cuts.filter fun c => c matches .bool _
    let usable : Option (Cut × Option Deriv) := cuts.findSome? fun cut =>
      match cut with
      | .bool c => (K.defined? c).map fun dc => (cut, some dc)
      | .data _ => some (cut, none)
    match usable with
    | some (Cut.bool c, some dc) =>
      match solveIn E locals (s.addHyp (Atom.truth c)) (depth - 1) budget frozen with
      | (some pt, budget) =>
        match solveIn E locals (s.addHyp (.same c (.bool false))) (depth - 1) budget frozen with
        | (some pf, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | (none, budget) => (none, budget)
    | some (Cut.data x, _) =>
      let split : Option (List (Sequent × List Local × Term) × Nat × List (List Nat)) := do
        let d ← match s.vars.lookup x with
          | some (.data d) => some d
          | _ => none
        let fresh := freshFields E.P d (nextVar s locals)
        let cases ← splitCases E locals s x [] fresh
        some (cases, d, fresh)
      match split with
      | some (cases, d, fresh) =>
        let recursive := (cases.zip fresh).flatMap fun ((caseSeq, _, _), names) =>
          names.filter fun n => caseSeq.vars.lookup n == some (.data d)
        let (proofs, budget) := cases.foldl (fun (acc : Option (List Proof) × Nat) (caseSeq, caseLocals, _) =>
          match acc with
          | (some done, budget) =>
            match solveIn E caseLocals caseSeq (depth - 1) budget (frozen ++ recursive) with
            | (some p, budget) => (some (done ++ [p]), budget)
            | (none, budget) => (none, budget)
          | (none, budget) => (none, budget)) (some [], budget)
        ((proofs.map fun ps => wrap (.split x [] fresh ps)), budget)
      | none => (none, budget)
    | _ => (none, budget)

def solve (E : Scope) (locals : List Local) (s : Sequent) (depth : Nat) : Option Proof :=
  (solveIn E locals s depth 48).1

-- what a hint says, read against the law it is for
structure Reading where
  -- the law's own parameters
  params : List (Nat × Ty)
  -- what the splits so far put in place of a variable
  σ : List (Nat × Term) := []

def Reading.term (R : Reading) (K : Kit) (e : SExp) : Option Term :=
  match Wire.term e with
  | .ok t => some (K.norm (t.subst (fun i => R.σ.lookup i))).1
  | .error _ => none

def Reading.terms (R : Reading) (K : Kit) (e : SExp) : Option (List Term) :=
  match e with
  | .list xs => xs.mapM (R.term K)
  | _ => none

-- the parameters a self-application changes, other than the one split on: the hypothesis is over those
partial def generalized (params : List (Nat × Ty)) (x : Nat) : SExp → List Nat
  | .list [.atom "self", .list args, rest] =>
    let here := (params.zip args).filterMap fun ((i, ty), a) =>
      if i == x then none else
      match Wire.term a with
      | .ok t => if t.beq (.var i ty) then none else some i
      | .error _ => some i
    here ++ generalized params x rest
  | .list xs => xs.flatMap (generalized params x)
  | _ => []

-- a lemma applied, its premises shown here, and its claim cut into the hypotheses
def applyLemma (E : Scope) (locals : List Local) (s : Sequent) (k : Nat) (L : Sequent) (args : List Term) :
    Option (Sequent × (Proof → Proof)) := do
  let K := kitOf E s
  let ds ← args.mapM K.defined?
  let σ := substOfList (namesOf L.vars) args
  let prems ← L.hyps.mapM fun h => match h.subst σ with
    | .same p (.bool true) => K.prove p
    | _ => none
  let a := L.goal.subst σ
  let _ := locals
  some (s.addHyp a, fun p => .cut a (.lemma k args ds prems) p)

partial def follow (E : Scope) (R : Reading) (locals : List Local) (s : Sequent) (hint : SExp) : Option Proof := do
  let K := kitOf E s
  match hint with
  | .atom "done" => solve E locals s E.depth
  | .list [.atom "use", k, args, rest] => do
    let k ← (Wire.nat k).toOption
    let idx ← E.index.lookup k
    let L ← E.known[idx]?
    let args ← R.terms K args
    let (s', wrap) ← applyLemma E locals s idx L args
    wrap <$> follow E R locals s' rest
  | .list [.atom "self", .list args, rest] => do
    let args ← args.mapM (R.term K)
    -- the hypothesis of the split whose field the application descends into
    let found := locals.zipIdx.findSome? fun (L, j) =>
      match L.field with
      | some n =>
        let names := args.any fun a => match a with
          | .var m _ => m == n
          | _ => false
        if names then some (L, j) else none
      | none => none
    -- or, in a proof by `law::decreases`, the hypothesis of that induction
    let found := found <|> locals.zipIdx.find? (·.1.measure)
    let (L, j) ← found
    let ihArgs := L.seq.vars.filterMap fun (i, _) =>
      (R.params.zip args).find? (·.1.1 == i) |>.map (·.2)
    let (s', wrap) ← applyLemma E locals s (E.known.length + j) L.seq ihArgs
    wrap <$> follow E R locals s' rest
  | .list [.atom "induct", m, rest] => do
    let m ← R.term K m
    let gen := (R.params.map (·.1)).filter fun i => s.vars.any (·.1 == i)
    let (E', body, locals', wrap) ← induction E locals s m gen none
    wrap <$> follow E' R locals' body rest
  | .list [.atom "assert", t, rest] => do
    let t ← R.term K t
    match K.prove t with
    | some d =>
      let a := Atom.truth t
      (Proof.cut a d) <$> follow E R locals (s.addHyp a) rest
    | none => do
      let dt ← K.defined? t
      let pt ← follow E R locals (s.addHyp (Atom.truth t)) rest
      let pf ← solve E locals (s.addHyp (.same t (.bool false))) E.depth
      some (.boolCases t dt pt pf)
  | .list [.atom "if", c, whenTrue, whenFalse] => do
    let c ← R.term K c
    let dc ← K.defined? c
    let pt ← follow E R locals (s.addHyp (Atom.truth c)) whenTrue
    let pf ← follow E R locals (s.addHyp (.same c (.bool false))) whenFalse
    some (.boolCases c dc pt pf)
  | .list (.atom "match" :: subject :: arms) => do
    let x ← match R.term K subject with
      | some (.var x (.data _)) => some x
      | _ => none
    let d ← match s.vars.lookup x with
      | some (.data d) => some d
      | _ => none
    let gen := (arms.flatMap (generalized R.params x)).eraseDups
    let fresh := freshFields E.P d (nextVar s locals)
    let cases ← splitCases E locals s x gen fresh
    if cases.length != arms.length then none else
    let proofs ← (cases.zip arms).mapM fun ((caseSeq, caseLocals, built), arm) =>
      match arm with
      | .list [_, armHint] =>
        follow E { R with σ := (x, built) :: R.σ.map (fun (i, t) => (i, t.subst (single x built))) }
          caseLocals caseSeq armHint
      | _ => none
    some (.split x gen fresh proofs)
  | _ => none

-- each of `vars` that is a struct, a datatype of one constructor that does not hold itself, split
-- into its fields: one case, and a field read off it becomes a variable bit-blasting can read
def splitProductsOf (E : Scope) (R : Reading) (s : Sequent) (vars : List (Nat × Ty)) :
    Sequent × Reading × (Proof → Proof) :=
  vars.foldl (fun (s, R, wrap) (x, ty) =>
    let single : Option (Sequent × Reading × (Proof → Proof)) := do
      let d ← match ty with
        | .data d => some d
        | _ => none
      let D ← E.P.datatypes[d]?
      let C ← match D.ctors with
        | [C] => some C
        | _ => none
      if C.fields.contains (.data d) then none
      let fresh := freshFields E.P d (nextVar s [])
      let cases ← splitCases E [] s x [] fresh
      let (caseSeq, _, built) ← cases.head?
      some (caseSeq, { R with σ := (x, built) :: R.σ.map (fun (i, t) => (i, t.subst (single x built))) },
        fun p => wrap (.split x [] fresh [p]))
    single.getD (s, R, wrap)) (s, R, id)

-- every struct variable split, and the struct fields that split gives, a few levels deep: a field
-- of a field is a projection bit-blasting cannot read until it is a variable
def splitProducts (E : Scope) (R : Reading) (s : Sequent) : Sequent × Reading × (Proof → Proof) :=
  let rec go : Nat → Sequent → Reading → List (Nat × Ty) → (Proof → Proof) → Sequent × Reading × (Proof → Proof)
    | 0, s, R, _, wrap => (s, R, wrap)
    | fuel + 1, s, R, vars, wrap =>
      let (s', R', inner) := splitProductsOf E R s vars
      let fresh := s'.vars.filter fun (x, _) => !s.vars.any (·.1 == x)
      if fresh.isEmpty then (s', R', fun p => wrap (inner p))
      else go fuel s' R' fresh (fun p => wrap (inner p))
  go 8 s R s.vars id

-- a law's certificate: from its hint, or by searching when the hint leads nowhere
def certify (E : Scope) (law : Law) (hint : SExp) : Option Proof :=
  let (s, R, wrap) := splitProducts E { params := law.params } law.sequent
  match follow E R [] s hint with
  | some p => some (wrap p)
  | none => if hint matches .atom "done" then none else (solve E [] s E.depth).map wrap

-- `f(params) == f(params)`: what makes a call of a recursive function defined anywhere
def totality (F : Function) (fn : Nat) : Law :=
  let call := Term.app fn F.result (F.params.map fun (i, ty) => .var i ty)
  { params := F.params, premises := [], claim := .bin .eq .bool F.result call call }

-- holds an operation that has no value for some operands. a `stop` is not one: a projection is a
-- match whose other arms stop, and they are never taken
partial def _root_.EchoKernel.Term.partial : Term → Bool
  | .bin op _ _ a b => op == .div || op == .rem || op == .shl || op == .shr || a.partial || b.partial
  | .ctor _ _ args | .app _ _ args => args.any Term.partial
  | .match _ s arms => s.partial || arms.any Term.partial
  | .ite c t e => c.partial || t.partial || e.partial
  | .un _ _ _ a => a.partial
  | _ => false

partial def _root_.EchoKernel.Term.calls (fn : Nat) : Term → Bool
  | .app f _ args => f == fn || args.any (Term.calls fn)
  | .ctor _ _ args => args.any (Term.calls fn)
  | .match _ s arms => s.calls fn || arms.any (Term.calls fn)
  | .ite c t e => c.calls fn || t.calls fn || e.calls fn
  | .un _ _ _ a => a.calls fn
  | .bin _ _ _ a b => a.calls fn || b.calls fn
  | _ => false

-- a totality lemma by induction on one parameter of the function's own datatype, or else on the value
-- of an integer parameter, for a function that counts down or divides
def totalityProof (E : Scope) (F : Function) (fn : Nat) : Option Proof :=
  let law := totality F fn
  let s := law.sequent
  let byMeasure := fun (_ : Unit) => F.params.findSome? fun (x, ty) =>
    match ty with
    | .int .. => do
      let (E', body, locals, wrap) ← induction E [] s (.var x ty) (namesOf s.vars) (some fn)
      wrap <$> solve E' locals body 2
    | _ => none
  (F.params.findSome? fun (x, ty) =>
    match ty with
    | .data d =>
      let s := law.sequent
      let fresh := freshFields E.P d (s.maxVar + 1)
      match splitCases E [] s x [] fresh with
      | some cases =>
        let E' := { E with totals := E.totals ++ [(fn, E.known.length)] }
        match cases.mapM (fun (caseSeq, caseLocals, _) =>
            -- the hypothesis is this lemma at the field, so the kit may read the call there as defined
            let K := kitOf E' caseSeq
            let _ := K
            solve E caseLocals caseSeq 2) with
        | some proofs => some (.split x [] fresh proofs)
        | none => none
      | none => none
    | _ => none) <|> byMeasure ()

-- a loop's lemma: by induction on the first of echoc's measures that gets there, or on none
def loopProof (E : Scope) (law : Law) (fn : Nat) (measures : List Term) : Option Proof :=
  let s := law.sequent
  let byMeasure := measures.findSome? fun m => do
    let (E', body, locals, wrap) ← induction E [] s m (namesOf s.vars) (some fn)
    wrap <$> solve E' locals body E.depth
  byMeasure <|> solve E [] s E.depth

end EchoKernel.Builder
