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
  -- each sequence datatype with its mismatch function and the width of its length
  seqs : List (Nat × Nat × Nat) := []
  -- the functions the sequence theory speaks of by name, kept folded where stuck
  folded : List Nat := []
  -- the function each loop was read as
  loops : List Nat := []
  -- every function the sequence theory speaks of
  theory : List Nat := []
  -- the loop a lemma relating several of its calls is about: its induction is over one round of each,
  -- so each is unrolled even where a proven lemma of the loop could be read instead
  unrolling : Option Nat := none
  -- the functions whose proven laws a call of is read through first
  contracted : List Nat := []
  -- whether a contracted call its law was read at stays as it is: what the law says, and not its body
  holding : Bool := false
  -- each proven stage of a loop, by its function: that a round keeps one of its invariants
  stages : List (Nat × Nat × Sequent) := []
  -- the loop whose lemma is being proven: its stages show the next round's premises
  staged : Option Nat := none
  -- each loop's lemma echoc asked for, its function and its measures: one an induction on a law's
  -- measure proves inside its own where the loop calls back into what the law is about
  loopLemmas : List (Nat × Law × List Term) := []
  -- the loops a lemma of the proof's own speaks of, proven where it was made: read through it, as through
  -- a proven loop lemma, never unrolled first
  localLoops : List Nat := []
  -- functions read only through the lemmas about them: no test of their bodies is a cut
  throughLemmas : List Nat := []
  -- where the law's own assumptions start in `known`
  assumedFrom : Nat := 0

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
  K.recordLearned (i := i) <| match h with
  | .same p (.bool true) =>
    match K.norm p with
    | (p', some d) =>
      if p'.sameAs p then K.hyp i h else
      { K.learn p' (.trans (.symm d) (.hyp i)) with truths := K.truths ++ [(i, p)] }
    | (_, none) => K.hyp i h
  | _ => K.hyp i h

-- a named term's case first: every other hypothesis is read with the term as its constructor
def namesTerm : Atom → Bool
  | .same _ (.bool _) => false
  | .same _ _ => true
  | _ => false

def kitWithout (E : Scope) (s : Sequent) (skip : Option Nat) (eager : Bool := false) : Kit :=
  let order := s.hyps.zipIdx.filter (namesTerm ·.1) ++ s.hyps.zipIdx.filter (!namesTerm ·.1)
  -- a call a proven law was read at, while the search holds them, stays as it is
  let held := if !E.holding then [] else s.hyps.filterMap fun h => match h with
    | .defined t@(.app f _ _) => if E.contracted.contains f then some t else none
    | _ => none
  -- each hypothesis learned is work the law's steps pay for: past them the kit learns none
  let order := if spendMany s order.length && noteWork s 0 1 order.length then order else []
  let K := order.foldl (fun K (h, i) => if skip == some i then K else learnHyp K h i)
    { P := E.P, vars := s.vars, oracle := satOracle, totals := E.totals, guarded := E.guarded, eager,
      folded := E.folded, theory := E.theory, memo := freshMemo s, held, heldFns := E.throughLemmas,
      rewrites := theoryRewrites E.theory E.guarded, loops := E.loops }
  -- an `if` learned before a later hypothesis decided its condition is learned again under all of them
  s.hyps.zipIdx.foldl (fun K (h, i) =>
    if skip == some i then K else
    match h with
    | .same p@(.ite ..) (.bool true) =>
      match K.norm p with
      | (p', some d) => if K.facts.any (·.1.sameAs p') then K else K.recordLearned (K.learn p' (.trans (.symm d) (.hyp i))) i true
      | (_, none) => K
    | _ => K) K

def kitOf (E : Scope) (s : Sequent) : Kit := kitWithout E s none

-- the kit of `s` grown by the hypotheses `s` gained past `start`, each learned under all before it
def kitGrown (E : Scope) (K : Kit) (s : Sequent) (start : Nat) : Kit :=
  let fresh := s.hyps.zipIdx.drop start
  if !spendMany s fresh.length || !noteWork s 0 0 fresh.length then K else
  fresh.foldl (fun K (h, i) =>
    let K := learnHyp K h i
    match h with
    | .defined t@(.app f _ _) => if E.holding && E.contracted.contains f then { K with held := K.held ++ [t] } else K
    | _ => K) K

def _root_.EchoKernel.Sequent.addHyp (s : Sequent) (a : Atom) : Sequent := { s with hyps := s.hyps ++ [a] }

-- a kit and the sequent it learned: a sequent that extends it grows the kit by what it adds
structure Line where
  s : Sequent
  K : Kit

-- whether `s` is `base` with hypotheses added after its own, none of them naming a term: a named
-- term's case is learned before everything else, so a kit that learned the others first is not its
def _root_.EchoKernel.Sequent.extends (s base : Sequent) : Bool :=
  base.hyps.length ≤ s.hyps.length && s.vars.length == base.vars.length &&
    (s.vars.zip base.vars).all (fun (a, b) => a.1 == b.1 && a.2 == b.2) &&
    (s.hyps.zip base.hyps).all (fun (a, b) => a.sameAs b) &&
    !(s.hyps.drop base.hyps.length).any namesTerm

-- whether a term holds one of the digests as a subterm
partial def mentionsAny (lhs : Std.HashSet UInt64) (t : Term) : Bool :=
  (walk t {}).1
where
  -- a subterm met again is not walked again
  walk (t : Term) (seen : Std.HashSet UInt64) : Bool × Std.HashSet UInt64 :=
    if lhs.contains t.digest then (true, seen) else
    if seen.contains t.digest then (false, seen) else
    let seen := seen.insert t.digest
    let all := fun (ts : List Term) => ts.foldl (fun (acc : Bool × Std.HashSet UInt64) u =>
      if acc.1 then acc else walk u acc.2) (false, seen)
    match t with
    | .ctor _ _ args | .app _ _ args => all args
    | .match _ x arms => all (x :: arms)
    | .ite c a b => all [c, a, b]
    | .un _ _ _ a => all [a]
    | .bin _ _ _ a b => all [a, b]
    | _ => (false, seen)

-- an `if` a hypothesis gave whose learned form a rule the kit gained since `before` rewrites, learned
-- again under all of them: what learning a sequent afresh does for every `if`, done for the ones
-- the new rules reach
def relearnReached (before : Kit) (K : Kit) (s : Sequent) : Kit :=
  let lhs : Std.HashSet UInt64 := (K.rules.drop before.rules.length).foldl (fun h r => h.insert r.lhs.digest) {}
  if lhs.isEmpty then K else
  s.hyps.zipIdx.foldl (fun K (h, i) =>
    match h with
    | .same p@(.ite ..) (.bool true) =>
      let mine := K.learned.filter (·.hyp == i)
      let forms := p :: mine.flatMap fun l => ((K.facts.drop l.facts.1).take (l.facts.2 - l.facts.1)).map (·.1)
      if !forms.any (mentionsAny lhs) then K else
      -- in place of what it was learned again as before
      let K := K.dropLearned fun l => l.hyp == i && l.again
      match K.norm p with
      | (p', some d) => if K.facts.any (·.1.sameAs p') then K else K.recordLearned (K.learn p' (.trans (.symm d) (.hyp i))) i true
      | (_, none) => K
    | _ => K) K

-- the kit of `s`: grown from the line's where `s` extends its sequent, a memo of its own holding the
-- line's, else learned afresh. `eager` for a kit that learns eagerly
def kitAt (E : Scope) (line : Option Line) (s : Sequent) (eager : Bool := false) : Kit :=
  match line with
  | some L =>
    if L.K.eager != eager || !s.extends L.s then kitWithout E s none eager
    else if s.hyps.length == L.s.hyps.length then L.K
    else
      let K := { L.K with memo := forkMemo L.K.memo s }
      relearnReached K (kitGrown E K s L.s.hyps.length) s
  | none => kitWithout E s none eager

-- `same p false` read as the truth `!p`, which the bit-vector rule can use
def negatedTruths (s : Sequent) : Sequent × (Proof → Proof) :=
  s.hyps.zipIdx.foldl (fun (s, wrap) (h, i) =>
    match h with
    | .same p (.bool false) =>
      if s.hyps.any (·.sameAs (Atom.truth (.un .not .bool .bool p))) then (s, wrap) else
      let z := s.maxVar + 1
      let template := Atom.truth (.un .not .bool .bool (.var z .bool))
      let d := Deriv.rewrite z template (.hyp i) (.compute (.un .not .bool .bool (.bool false)) (.bool true) 10)
      let a := Atom.truth (.un .not .bool .bool p)
      (s.addHyp a, fun p => wrap (.cut a d p))
    | _ => (s, wrap)) (s, id)

-- `same false true`: a hypothesis the others make false, or hypotheses the linear rule refutes. with
-- `bits`, or hypotheses bit-blasting refutes
def contradiction (E : Scope) (s : Sequent) (K : Kit) (bits : Bool := true) : Option Deriv :=
  match s.hyps.zipIdx.findSome? (fun (h, i) =>
      match h with
      | .same p (.bool true) =>
        match (K.without i).norm p with
        | (.bool false, some d) => some (Deriv.trans (.symm d) (.hyp i))
        | _ => none
      | _ => none) with
  | some d => some d
  | none => K.linProveAtoms (.bool false) <|>
      (if bits then K.bvProve (.bool false) <|> K.bvProveAtoms (.bool false) else none)

-- `same p true` from a derivation of `same false true`, through a hole `z` that `p` does not use
def exFalsoFrom (z : Nat) (dFalse : Deriv) (p : Term) : Deriv :=
  let template := Atom.same (.ite (.var z .bool) (.bool true) p) (.bool true)
  let whenTrue := Deriv.iteTrue (.bool true) (.bool true) p (.refl (.bool true))
  let whenFalse := Deriv.rewrite z template dFalse whenTrue
  .trans (.symm (.iteFalse (.bool false) (.bool true) p (.refl (.bool false)))) whenFalse

-- `same p true` from `same false true`: whatever follows from a contradiction
def exFalso (E : Scope) (s : Sequent) (K : Kit) (p : Term) (bits : Bool := true) : Option Deriv := do
  let dFalse ← contradiction E s K bits
  some (exFalsoFrom K.hole dFalse p)

-- a proof that the hypotheses over `vars` contradict each other, read as a proof of `same p true`:
-- each leaf's `same false true` carried to it, a split's cases at the case's `p`
partial def fromFalse (P : Program) (vars : List (Nat × Ty)) (p : Term) : Proof → Option Proof
  | .close d => some (.close (exFalsoFrom (max 1000000 (p.maxVar + 1)) d p))
  | .cut a d q => (fromFalse P vars p q).map (.cut a d)
  | .boolCases t d a b => do pure (.boolCases t d (← fromFalse P vars p a) (← fromFalse P vars p b))
  | .induct m k gen d body => (fromFalse P (vars ++ [(k, tyOf m)]) p body).map (.induct m k gen d)
  | .name t z d body => (fromFalse P (vars ++ [(z, tyOf t)]) p body).map (.name t z d)
  | .lemma L pL body => (fromFalse P vars p body).map (.lemma L pL)
  | .split x gen fresh cases => do
    let d ← match vars.lookup x with
      | some (.data d) => some d
      | _ => none
    let D ← P.datatypes[d]?
    let shape : Sequent := { vars, hyps := [], goal := Atom.truth (.bool false) }
    let cases' ← (((D.ctors.zip fresh).zip cases).zipIdx).mapM fun (((C, names), q), c) =>
      let (caseSeq, _) := splitCase shape x d c gen names C.fields
      fromFalse P caseSeq.vars (p.subst (single x (.ctor d c (fieldVars names C.fields)))) q
    pure (.split x gen fresh cases')
  | .theory .. => none

def close (E : Scope) (s : Sequent) (K : Kit) : Atom → Option Deriv
  | .same p (.bool true) =>
    match K.prove p with
    | some d => some d
    | none => exFalso E s K p
  | .defined t => K.defined? t
  | _ => none

-- `close` without bit-blasting: what normalizing and the linear rule show, cheap enough to ask of both
-- cases of every split
def closeCheaply (E : Scope) (s : Sequent) (K : Kit) : Atom → Option Deriv
  | .same p (.bool true) =>
    let K := { K with bits := false }
    let (p', d) := K.norm p
    let d := d.getD (.refl p)
    match p' with
    | .bool true => some d
    | _ => ((K.linProveAtoms p').map (.trans d)) <|> exFalso E s K p false
  | _ => none

inductive Cut where
  | bool (c : Term)
  | data (x : Nat)
  -- a value a contracted call answers, named and split on its constructors
  | name (t : Term)
  -- a signed dividend at least zero: until its sign is known nothing relates a division's parts to it
  | sign (c : Term)

-- the cuts in sight, and after them those only a loop unrolled shows
abbrev Cuts := List Cut × List Cut

def Cut.key : Cut → UInt64
  | .bool c => mixHash 1 c.digest
  | .data x => mixHash 2 (hash x)
  | .name t => mixHash 3 t.digest
  | .sign c => mixHash 4 c.digest

-- each cut once, where it first appears
def dedupCuts : List Cut → List Cut
  | [] => []
  | [c] => [c]
  | cuts => (cuts.foldl (fun (acc : Std.HashSet UInt64 × Array Cut) c =>
      if acc.1.contains c.key then acc else (acc.1.insert c.key, acc.2.push c)) ({}, #[])).2.toList

-- a cut met again says nothing new, and a term shared below another would double them at every level
def Cuts.join (xs : List Cuts) : Cuts := (dedupCuts (xs.flatMap (·.1)), dedupCuts (xs.flatMap (·.2)))

-- what one call unfolded to was found to hold, by the depth it was read to: a call the goal and its
-- facts mention many times, a loop's among them, is unfolded and read once
structure CutMemo where
  calls : Std.HashMap (UInt64 × Nat) Cuts := {}
  -- and what any other term holds, by where it was met: the calls unfolded around it
  terms : Std.HashMap (UInt64 × UInt64) Cuts := {}

-- a stuck value a contracted call answers, of several constructors none of which holds its datatype
def nameable (P : Program) (contracted : List Nat) (t : Term) : Bool :=
  !contracted.isEmpty && t.closedFields && !(t matches .var .. | .ctor ..) &&
    (match tyOf t with
     | .data d => (P.datatypes[d]?.map fun D => D.ctors.length > 1 && !D.ctors.any (·.fields.contains (.data d))).getD false
     | _ => false) &&
    !(appsOf contracted t).isEmpty

-- is `t` somewhere in the term
partial def _root_.EchoKernel.Term.holds (t : Term) : Term → Bool := fun u =>
  t.sameAs u || match u with
    | .ctor _ _ args | .app _ _ args => args.any t.holds
    | .match _ s arms => t.holds s || arms.any t.holds
    | .ite c a b => t.holds c || t.holds a || t.holds b
    | .un _ _ _ a => t.holds a
    | .bin _ _ _ a b => t.holds a || t.holds b
    | _ => false

def Cut.isName : Cut → Bool
  | .name _ => true
  | _ => false

-- where evaluation is stuck, in the order a strict evaluation reaches it
-- what unrolling a loop in `read` shows comes second; `seen`: arguments already scanned. `unrolling`:
-- the loop a lemma by induction is about, whose call one step on is the hypothesis's and comes second
-- `held`: a value answered below a call its contract covers is not offered as a name
partial def candidatesIn (K : Kit) (vars : List (Nat × Ty)) (read : List Nat) (unrolling : Option Nat)
    (loops : List Nat) (contracted : List Nat) (held : Bool) (through : List Nat) (depth : Nat) (seen : List Term) (place : UInt64)
    (t : Term) : StateM CutMemo Cuts := do
  if t.isLeaf then return ([], [])
  if let some found := (← get).terms[(t.digest, place)]? then return found
  let found ← here
  modify fun memo => { memo with terms := memo.terms.insert (t.digest, place) found }
  return found
where here : StateM CutMemo Cuts := do
  if seen.any (·.sameAs t) then return ([], [])
  -- reading a term for a split is work like normalizing it
  if !spendMany t 1 then return ([], [])
  let go := candidatesIn K vars read unrolling loops contracted held through depth seen place
  match t with
  | .ite c a b =>
    let here := if c matches .bool _ then [] else if c.closedFields then [Cut.bool c] else []
    -- the test itself before what it reads: split, it decides the branch whatever a callee it
    -- reads would have taken, where the callee's own tests multiply below it
    -- a value only a branch answers waits for the test that takes the branch
    let branch := fun (cs : Cuts) => if !held || here.isEmpty then cs else
      let waits := fun (x : Cut) => match x with
        | .name t => !t.holds c
        | _ => false
      (cs.1.filter (!waits ·), cs.2 ++ cs.1.filter waits)
    return Cuts.join [(here, []), ← go c, branch (← go a), branch (← go b)]
  | .match _ s _ =>
    match s with
    | .var x (.data _) => return if vars.any (·.1 == x) then ([Cut.data x], []) else ([], [])
    | _ =>
      -- what a contracted call answers is split as a value: its law says what each case holds
      if nameable K.P contracted s then return Cuts.join [([Cut.name s], []), ← go s] else go s
  | .app fn _ args =>
    let inner := Cuts.join (← args.mapM go)
    match K.P.functions[fn]? with
    | some F =>
      match F.body with
      | some body =>
        -- a function read only through what is known of it: no test of its body is a cut
        if depth == 0 || through.contains fn then return inner
        let (now, later) ← match (← get).calls[(t.digest, depth)]? with
          | some found => pure found
          | none => do
            -- the body as the goal would read it, its own calls kept: a test of a callee's answer is
            -- then the same term a split on it adds, and the callee's tests are read one level down
            let unfolded := ({ K with normal := args }.norm (body.subst (substOfList (namesOf F.params) args))).1
            let found ← candidatesIn K vars read unrolling loops contracted held through (depth - 1) (args ++ seen) (mixHash place t.digest) unfolded
            modify fun memo => { memo with calls := memo.calls.insert (t.digest, depth) found }
            pure found
        -- a loop whose lemma is proven is read through the lemma: unrolled, it only nests deeper. an
        -- induction hypothesis is no such lemma, its own proof unrolling the call once
        let stepped := unrolling == some fn && !args.all (· matches .var ..)
        if body.mentions fn && (read.contains fn || stepped) then return (inner.1, inner.2 ++ now ++ later)
        -- a call a proven law speaks of is read through that law: its body's tests only after
        else if contracted.contains fn then
          let below := now ++ later
          return (inner.1, inner.2 ++ (if held then below.filter (!·.isName) else below))
        -- a loop's call a hypothesis reads: its own test first, what it was handed only through it
        else if body.mentions fn && loops.contains fn then return (now, later ++ inner.1 ++ inner.2)
        else return (inner.1 ++ now, inner.2 ++ later)
      | none => return inner
    | none => return inner
  | .ctor _ _ args => return Cuts.join (← args.mapM go)
  -- a truth cast to an integer is 0 or 1, which only its cases say
  | .un .cast _ .bool a =>
    let (now, later) ← go a
    return (now, later ++ if a.closedFields && !(a matches .bool _) then [Cut.bool a] else [])
  | .un _ _ _ a => go a
  | .bin op _ aty a b =>
    -- two values of a datatype compared: splitting a variable of it decides the comparison
    let here := match op, aty, a, b with
      | .eq, .data _, .var x _, _ | .eq, .data _, _, .var x _ => if vars.any (·.1 == x) then [Cut.data x] else []
      | _, _, _, _ => []
    -- two sequences compared: whether they are one, which learned is each read as the other
    let compared := if opaqueTruth K.P t && op == .eq && t.closedFields && !(a matches .ctor ..) && !(b matches .ctor ..)
      then [Cut.bool t] else []
    -- a signed division by a literal: the dividend's sign, which relates the parts to it
    let sign := match op, aty, b with
      | .div, .int w true, .int _ c | .rem, .int w true, .int _ c =>
        if positiveLit w c && a.closedFields then [Cut.sign (.bin .le .bool aty (.int aty 0) a)] else []
      | _, _, _ => []
    return Cuts.join [← go a, ← go b, (here ++ sign, compared)]
  | _ => return ([], [])

-- the cuts of each term, every call among them unfolded and read once
-- a split on a signed dividend's sign, ranked ahead of every test
def Cut.isSign : Cut → Bool
  | .sign _ => true
  | _ => false

def Cut.sameName : Cut → Cut → Bool
  | .name t, .name u => t.sameAs u
  | _, _ => false

-- a sign split is a split on its test
def Cut.asBool : Cut → Cut
  | .sign c => .bool c
  | c => c

def candidates (K : Kit) (vars : List (Nat × Ty)) (depth : Nat) (ts : List Term) (read : List Nat := [])
    (unrolling : Option Nat := none) (loops : List Nat := []) (contracted : List Nat := []) (through : List Nat := [])
    (held : Bool := false) : Cuts :=
  (Cuts.join <$> ts.mapM (candidatesIn K vars read unrolling loops contracted held through depth [] (hash depth))).run' {}

-- the conditions of every `if` in a term that chooses a value rather than a truth. one inside a
-- condition comes first, since the condition decides nothing until it does; a condition comes before
-- its branches', so a test that already decides itself is not split in every branch below it
-- an `if` in what a loop's call is handed chooses nothing until the call is read
partial def valueConds (loops : List Nat) : Term → List Term
  | .ite c a b => valueConds loops c ++ (if tyOf a == .bool then [] else [c]) ++ valueConds loops a ++ valueConds loops b
  | .app f _ args => if loops.contains f then [] else args.flatMap (valueConds loops)
  | .ctor _ _ args => args.flatMap (valueConds loops)
  | .match _ s _ => valueConds loops s
  | .un _ _ _ a => valueConds loops a
  | .bin _ _ _ a b => valueConds loops a ++ valueConds loops b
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
def useLocals (E : Scope) (locals : List Local) (s : Sequent) (line : Option Line := none) : Sequent × (Proof → Proof) :=
  locals.zipIdx.foldl (fun (s, wrap) (L, j) =>
    if !L.seq.vars.isEmpty || s.hyps.any (·.sameAs L.seq.goal) then (s, wrap) else
    let K := kitAt E line s
    match L.seq.hyps.mapM (fun h => match h with
      | .same p (.bool true) => K.prove p
      | .defined t => K.defined? t
      | _ => none) with
    | some prems =>
      let d := Deriv.lemma (E.known.length + j) [] [] prems
      (s.addHyp L.seq.goal, fun p => wrap (.cut L.seq.goal d p))
    | none => (s, wrap)) (s, id)

-- the premises of the induction hypotheses not shown: what the theory says of the calls in them may show them
def unshownLocalPremises (E : Scope) (locals : List Local) (s : Sequent) (line : Option Line := none) : List Term :=
  let K := kitAt E line s
  locals.flatMap fun L =>
    if !L.seq.vars.isEmpty || s.hyps.any (·.sameAs L.seq.goal) then [] else
    L.seq.hyps.filterMap fun h => match h with
      | .same p (.bool true) => if (K.prove p).isSome then none else some p
      | _ => none

-- `f(params) == f(params)` says only that f is defined, which `defined?` already reads
def _root_.EchoKernel.Sequent.isTotality (L : Sequent) : Bool :=
  match L.goal with
  | .same (.bin .eq _ _ x y) (.bool true) => x.sameAs y
  | _ => false

-- the tests a term makes on its way to a value, its arguments' own left out
def testsAlong : Term → List Term
  | .ite c a b => c :: testsAlong a ++ testsAlong b
  | _ => []

-- every distinct subterm, outermost first: one met again is not walked again, as in `appsOf`
partial def subtermsOf (t : Term) : List Term :=
  (walk t ({}, #[])).2.toList
where
  walk (t : Term) (st : Std.HashSet UInt64 × Array Term) : Std.HashSet UInt64 × Array Term :=
    if st.1.contains t.digest then st else
    let st := (st.1.insert t.digest, st.2.push t)
    match t with
    | .ctor _ _ args | .app _ _ args => args.foldl (fun acc a => walk a acc) st
    | .match _ x arms => arms.foldl (fun acc a => walk a acc) (walk x st)
    | .ite c a b => walk b (walk a (walk c st))
    | .un _ _ _ a => walk a st
    | .bin _ _ _ a b => walk b (walk a st)
    | _ => st


-- a lemma's arguments at a call in sight. the lemma's own call of the function, read as this one,
-- binds what it names; a lemma whose claim does not call it takes the arguments in order. a variable
-- still free is bound where the claim's left side reads as a term in sight, then where a premise
-- reads as a truth in hand
def lemmaArguments (L : Sequent) (call : Term) (sight truths : List Term) : List (List Term) :=
  let names := namesOf L.vars
  let starts := callBindings L call
  let freeIn := fun (σ : List (Nat × Term)) => names.filter fun i => (List.lookup i σ).isNone
  let viaSight := starts.flatMap fun σ =>
    if (freeIn σ).isEmpty then [σ] else
    match L.goal with
    | .same (.bin .eq _ _ lhs _) (.bool true) => sight.filterMap (matchPat (freeIn σ) σ lhs ·)
    | _ => [σ]
  let viaPremises := L.hyps.foldl (fun acc h =>
    match h with
    | .same p (.bool true) => acc.flatMap fun σ =>
      let free := freeIn σ
      if p.varsIn (fun i => !free.contains i) then [σ] else truths.filterMap (matchPat free σ p ·)
    | _ => acc) viaSight
  viaPremises.filterMap fun σ => names.mapM (List.lookup · σ)

-- a premise of a loop's next round that a stage of the loop shows: the stage read at this round's own
-- values, where the round's path is decided, is that premise
def stageShows (E : Scope) (K : Kit) (fn : Nat) (p : Term) : Option Deriv :=
  let stages := if E.staged == some fn then E.stages.filter (·.1 == fn) else []
  if stages.isEmpty then none else
  let (p', dp) := K.norm p
  stages.findSome? fun (_, k, L) => do
    let claim := goalTerm L.goal
    let (t', dt) := K.norm claim
    if !t'.sameAs p' then none
    let args := L.vars.map fun (i, ty) => Term.var i ty
    let ds ← args.mapM K.defined?
    let prems ← L.hyps.mapM fun h => match h with
      | .same q (.bool true) => K.prove q
      | _ => none
    some (.trans (dp.getD (.refl p)) (.trans (.symm (dt.getD (.refl claim))) (.lemma k args ds prems)))

-- a claim relating a call to one of the same function at its arguments in another order is read only
-- where both are in sight: at one of them it would write the other in its place
def partnersIn (sight : List Term) (claim : Atom) (call : Term) : Bool :=
  match call with
  | .app fn _ args =>
    let handed := (args.map (·.digest)).mergeSort (· ≤ ·)
    (appsOf [fn] (goalTerm claim)).all fun
      | c@(.app _ _ args') => c.sameAs call || (args'.map (·.digest)).mergeSort (· ≤ ·) != handed || sight.any (·.sameAs c)
      | _ => true
  | _ => true

-- the claim of a lemma about a function, a loop's or an induction hypothesis, at each call of it in
-- sight where its premises hold: what the call is known to answer
-- `onlyExtra`: the calls in `extra` alone, as a law's arguments are where its premises are shown
-- also the premises a loop's lemma was not shown at, for the next round to read the calls in
-- `skip`: calls a round before this one tried under the same hypotheses, where they would fail again.
-- what it returns after those premises is the calls it tried, then the kit it grew
-- `line`: the kit `s` grows from
def useGuardedFrom (E : Scope) (s : Sequent) (extra : List Term := []) (onlyExtra : Bool := false)
    (skip : List Term := []) (line : Option Line := none) : Sequent × (Proof → Proof) × List Term × List Term × Option Line :=
  let lemmas := E.guarded.filter fun (_, _, L) => !L.isTotality
  if lemmas.isEmpty then (s, id, [], [], line) else
  let base := kitAt E line s
  -- every other call unfolded, and a contracted one kept, for its law to find it. its law read as a
  -- rewrite would answer the call away before it is found, so the search's own kit would unfold it
  let unread := base.rewrites.filter fun (_, _, L) => !E.contracted.any fun f => (goalTerm L.goal).mentions f
  let K := { base with eager := true, heldFns := E.contracted ++ E.throughLemmas, rewrites := unread }
  -- an argument a law is applied at, read as the calls it unfolds to
  -- one that computes away under them, as where two short sequences first differ, is kept as it stands too
  let given := extra.flatMap fun t => match (K.norm t).1 with
    | n@(.app ..) => [n]
    | n => if E.seqs.any fun (_, mm, _) => (match t with | .app f _ _ => f == mm | _ => false) then [n, t] else [n]
  -- the goal also as the search reads it, its calls folded: a lemma at a call there is one the
  -- search's own normal form meets
  let folded := if onlyExtra then [] else [({ K with eager := false }.norm (goalTerm s.goal)).1]
  let goalNow := (K.norm (goalTerm s.goal)).1
  -- what the lemma of a loop the goal reads says at its call, read under the others: under its own
  -- rule it is only `true`, and the calls its exit is read at out of sight
  let goalLoops := appsOf E.loops goalNow
  -- the round a loop's own lemma is about to read: its tests call what a law speaks of, and are split
  -- before the loop unfolds
  let roundsOf := match E.holding, E.staged with
    | true, some g => ((appsOf [g] goalNow).filterMap fun call => match call with
      | .app _ _ xs => do
        let F ← E.P.functions[g]?
        let body ← F.body
        some ((testsAlong (body.subst (substOfList (namesOf F.params) xs))).filterMap fun c =>
          if (appsOf (E.guarded.map (·.1)) c).isEmpty then none else some (K.norm c).1)
      | _ => none).flatten
    | _, _ => []
  let terms := if onlyExtra then given else goalNow :: folded ++ K.truths.map (fun (i, p) => match (K.norm p).1 with
      | .bool true =>
        if !(appsOf E.loops p).any (fun c => goalLoops.any (·.sameAs c)) then .bool true
        else ((K.without i).norm p).1
      | q => q) ++ given ++ roundsOf
  -- each call as the kit reads it, so one value spelled two ways is one call
  -- a lemma relating several calls of a loop reads each call as the kit does, or one value spelled two ways,
  -- a read parameter rewritten in one and not in the other, is two applications of it each round
  let found := terms.flatMap (appsOf (lemmas.map (·.1)))
  let found := if E.unrolling.isSome then (found.map fun c => (K.norm c).1).filter (· matches .app ..) else found
  let calls := (dedupTerms found).filter fun c => !skip.any (·.sameAs c)
  -- only a lemma with variables of its own reads the terms in sight
  let sight := if lemmas.any (fun (fn, _, L) => (namesOf L.vars).length > (match K.P.functions[fn]? with
      | some F => F.params.length
      | none => 0)) then dedupTerms (terms.flatMap subtermsOf) else []
  -- a fact's call at the arguments the kit reads too: the fact itself is only `true` under its own rule
  let truths := dedupTerms (K.truths.map (·.2) ++ K.truths.map (fun (_, p) => (K.norm p).1) ++
    (if sight.isEmpty then [] else K.truths.filterMap fun (_, p) => match p with
      | .app f ty args => some (.app f ty (args.map fun a => (K.norm a).1))
      | _ => none))
  -- the kit is the sequent's, grown by each lemma added
  let (s, wrap, grown, unshown) := calls.foldl (fun (s, wrap, K, unshown) call =>
    match call with
    | .app fn _ _ =>
      (lemmas.filter (·.1 == fn)).foldl (fun (s, wrap, K, unshown) (_, k, L) =>
        (lemmaArguments L call sight truths).foldl (fun (s, wrap, K, unshown) args =>
          let σ := substOfList (namesOf L.vars) args
          let a := L.goal.subst σ
          -- each application tried is work the law's steps pay for
          if s.hyps.any (·.sameAs a) || !partnersIn found a call || !spendMany args 1 then (s, wrap, K, unshown) else
          let found : Option (List Deriv × List Deriv × List Nat) := do
            let ds ← args.mapM K.defined?
            -- the last premise first: an induction hypothesis's is that the measure is smaller, which
            -- fails at once at the call the induction is about
            let prems ← L.hyps.reverse.mapM fun h => match h.subst σ with
              | .same p (.bool true) => stageShows E K fn p <|> K.prove p
              | _ => none
            let claim ← match a with
              | .same p (.bool true) => some p
              | _ => none
            let path ← strictPath call claim
            some (ds, prems.reverse, path)
          match found with
          | some (ds, prems, path) =>
            -- the call is defined as a hypothesis of its own, ahead of the claim, so learning the claim
            -- and every later use of the call refer to it rather than proving it again
            let lemma := Deriv.lemma k args ds prems
            let defined := Atom.defined call
            let dDef := path.foldl (fun d j => Deriv.strict d j) (.definedOfSame lemma (.leaf (.bool true)))
            let s' := (s.addHyp defined).addHyp a
            (s', fun p => wrap (.cut defined dDef (.cut a lemma p)), kitGrown E K s' s.hyps.length, unshown)
          | none =>
            -- a loop's premise is not in sight, so what the theory says of the calls in it is not either
            let premises := if E.loops.contains fn then L.hyps.filterMap (fun h => match h.subst σ with
              | .same p (.bool true) => some p
              | _ => none) else []
            (s, wrap, K, unshown ++ premises)) (s, wrap, K, unshown)) (s, wrap, K, unshown)
    | _ => (s, wrap, K, unshown)) (s, id, base, [])
  (s, wrap, dedupTerms unshown, calls, some ⟨s, grown⟩)

-- the same, its kit learned afresh
def useGuarded (E : Scope) (s : Sequent) (extra : List Term := []) (onlyExtra : Bool := false)
    (skip : List Term := []) : Sequent × (Proof → Proof) × List Term × List Term :=
  let (s, wrap, unshown, calls, _) := useGuardedFrom E s extra onlyExtra skip
  (s, wrap, unshown, calls)

-- again while it learns something: what one call is known to answer may show the premises of a lemma
-- at the call around it, or rewrite the term into one a lemma speaks of. a loop's premise not shown is
-- read in the next round, where what the theory says of its calls may show it
def useGuardedAllFrom (E : Scope) (s : Sequent) (fuel : Nat) (extra : List Term := []) (onlyExtra : Bool := false)
    (skip : List Term := []) (line : Option Line := none) : Sequent × (Proof → Proof) × Option Line :=
  match fuel with
  | 0 => (s, id, line)
  | fuel + 1 =>
    let (s', wrap, unshown, tried, line) := useGuardedFrom E s extra onlyExtra skip line
    let fresh := unshown.filter fun p => !extra.any (·.sameAs p)
    if s'.hyps.length == s.hyps.length && fresh.isEmpty then (s', wrap, line) else
    -- a call tried where nothing was learned since fails again: only the new ones are tried
    let skip := if s'.hyps.length == s.hyps.length then skip ++ tried else []
    -- a later round learns its sequent afresh: a kit grown round on round reads what one round's
    -- claims made of the calls in the next differently, and each round then finds twice the calls
    let (s'', wrap', line) := useGuardedAllFrom E s' fuel (extra ++ fresh) onlyExtra skip none
    (s'', fun p => wrap (wrap' p), line)

-- the same, its kits learned afresh
def useGuardedAll (E : Scope) (s : Sequent) (fuel : Nat) (extra : List Term := []) (onlyExtra : Bool := false)
    (skip : List Term := []) : Sequent × (Proof → Proof) :=
  let (s, wrap, _) := useGuardedAllFrom E s fuel extra onlyExtra skip
  (s, wrap)

-- where two sequences in a term are compared, the index where they first differ: the call that
-- extensionality reads them through
-- a value the call of the loop whose lemma is searched for answers, or a field of it: what the induction is
-- about, whose elements nothing says anything of until a round is read
def answeredByStaged (E : Scope) : Term → Bool
  | .match _ x _ => answeredByStaged E x
  | .app f _ _ => E.staged == some f
  | _ => false

def mismatchCalls (E : Scope) (t : Term) : List Term :=
  dedupTerms ((subtermsOf t).filterMap fun u => match u with
    | .bin .eq .bool (.data d) x y =>
      if x.sameAs y || answeredByStaged E x || answeredByStaged E y then none else
      (E.seqs.find? (·.1 == d)).map fun (_, mm, w) =>
        Term.app mm (.int w false) [x, y, .int (.int w false) 0]
    | _ => none)

-- a sequence equality nothing else closed, read element by element: what the theory says at its mismatch
def extensional (E : Scope) (s : Sequent) (goal : Term) (line : Option Line := none) :
    Option (Sequent × (Proof → Proof) × Option Line) :=
  match mismatchCalls E goal with
  | [] => none
  | calls =>
    let (s', wrap, line) := useGuardedAllFrom E s 4 calls (line := line)
    if s'.hyps.length == s.hyps.length then none else some (s', wrap, line)

-- the one argument two calls differ at, when it is an integer
def differsAtIndex (a b : Term) : Option (Nat × Term × Term) :=
  match a, b with
  | .app f ty xs, .app g ty' ys =>
    if f != g || !(ty == ty') || xs.length != ys.length then none else
    match ((xs.zip ys).zipIdx.filter fun ((x, y), _) => !x.sameAs y) with
    | [((x, y), j)] => if tyOf x matches .int .. then some (j, x, y) else none
    | _ => none
  | _, _ => none

-- a call in the goal and another of the same function whose index the linear rule shows equal are one
-- value: a hypothesis, so bit-blasting reads them as one atom and normalizing the goal's as the other
def congruentCalls (E : Scope) (s : Sequent) (K : Kit) : Sequent × (Proof → Proof) :=
  let calls := fun (t : Term) => (subtermsOf t).filter (· matches .app ..)
  let goal := (K.norm (goalTerm s.goal)).1
  let sight := dedupTerms ((goal :: K.truths.map fun (i, p) => ((K.without i).norm p).1).flatMap calls)
  -- an element read where two sequences first differ, which only the facts speak of
  let differing := sight.filter fun t => match t with
    | .app _ _ args => args.any fun a => match a with
      | .app f .. => E.seqs.any (·.2.1 == f)
      | _ => false
    | _ => false
  let pairs := (dedupTerms (calls goal ++ differing)).flatMap fun a =>
    sight.filterMap fun b => (differsAtIndex a b).map fun (j, x, y) => (a, b, j, x, y)
  (pairs.take 16).foldl (fun (s, wrap) (a, b, j, x, y) =>
    let claim := Term.bin .eq .bool (tyOf a) a b
    if s.hyps.any fun h => h.sameAs (Atom.truth claim) || h.sameAs (Atom.truth (.bin .eq .bool (tyOf a) b a)) then (s, wrap) else
    let found : Option Deriv := do
      let dIndex ← K.linProveAtoms (.bin .eq .bool (tyOf x) x y)
      let db ← K.defined? b
      let hole := match a with
        | .app f ty xs => Term.app f ty (xs.set j (.var K.hole (tyOf x)))
        | t => t
      some (.rewrite K.hole (Atom.truth (.bin .eq .bool (tyOf a) hole b)) (.eqTrue dIndex) (.eqRefl .bool (tyOf a) db))
    match found with
    | some d => (s.addHyp (Atom.truth claim), fun p => wrap (.cut (Atom.truth claim) d p))
    | none => (s, wrap)) (s, id)

-- every truth with its calls unfolded, for bit-blasting, then the goal the same way. `line` is the eager
-- kit a sequent `s` extends grows from, and the one learned for `s` is handed back
def eagerlyFrom (E : Scope) (s : Sequent) (bits : Bool := true) (line : Option Line := none) : Option Proof × Option Line :=
  let base := kitAt E line s true
  let K := { base with bits }
  let (s', wrap) := s.hyps.zipIdx.foldl (fun (acc : Sequent × (Proof → Proof)) (h, i) =>
    let (t, w) := acc
    match h with
    | .same p (.bool true) =>
      -- under the others: under its own rule it is only `true`
      match (K.without i).norm p with
      | (p', some d) =>
        if p'.sameAs p then acc else
        let a := Atom.truth p'
        (t.addHyp a, fun q => w (.cut a (.trans (.symm d) (.hyp i)) q))
      | _ => acc
    | _ => acc) (s, id)
  let K' := { kitAt E (some ⟨s, base⟩) s' true with bits }
  ((close E s' K' s'.goal).map fun d => wrap (.close d), some ⟨s, base⟩)

-- the same, learned afresh
def eagerly (E : Scope) (s : Sequent) (bits : Bool := true) : Option Proof :=
  (eagerlyFrom E s bits).1

-- close a sequent, splitting where it is stuck. `budget` is how many sequents the whole search may
-- visit, threaded through every branch: depth alone lets a tree double at each level
partial def solveIn (E : Scope) (locals : List Local) (s : Sequent) (depth : Nat) (budget : Nat)
    (frozen : List Nat := []) (spare : Nat := 0) (line : Option Line := none) (eline : Option Line := none) :
    Option Proof × Nat :=
  -- the law's steps spent: nothing normalizes any more, and a split past here only guesses
  if budget == 0 || !spendMany s 0 || !noteWork s 1 0 0 then (none, 0) else
  let budget := budget - 1
  -- what a split takes apart: every case learns again what is learned below, and a fact learned here
  -- would be a premise of the induction hypothesis, which then asks for it at the field
  let arrived := s
  let (s, wrapNeg) := negatedTruths s
  let (s, wrapIH) := useLocals E locals s line
  let pending := unshownLocalPremises E locals s line
  -- an unshown premise is read a layer deeper each round
  let (s, wrapG, line) := useGuardedAllFrom E s 8 pending (line := line)
  -- again where what was learned shows a premise
  let (s, wrapIH2) := if pending.isEmpty then (s, id) else useLocals E locals s line
  let wrapG := fun p => wrapG (wrapIH2 p)
  let K := kitAt E line s
  let (s', wrapC) := congruentCalls E s K
  let (s, K) := if s'.hyps.length == s.hyps.length then (s, K) else (s', kitAt E (some ⟨s, K⟩) s')
  -- what a case that extends this sequent grows its kits from
  let line : Option Line := some ⟨s, K⟩
  let wrap := fun p => wrapNeg (wrapIH (wrapG (wrapC p)))
  -- a signed division whose dividend's sign is not known is linear once a split says which: bit-blasting
  -- it first can take the whole deadline
  let bits := !(depth > 0 && K.openSign (K.norm (goalTerm s.goal)).1)
  let closed := close E s { K with bits } s.goal
  match closed with
  | some d => (some (wrap (.close d)), budget)
  | none =>
  let (eag, eline) := eagerlyFrom E s bits eline
  match eag with
  | some p => (some (wrap p), budget)
  | none =>
  -- the goal is now whether the elements agree where the sequences first differ, if they do within
  -- their length: that test is the split. where that fails the search goes on as it would have
  let viaExt : Option Proof × Nat := match extensional E s (K.norm (goalTerm s.goal)).1 line with
    | some (s', wrapE, lineE) =>
      let K' := kitAt E lineE s'
      let lineE : Option Line := some ⟨s', K'⟩
      let split := match (K'.norm (goalTerm s'.goal)).1 with
        | .ite c _ _ => (K'.defined? c).map (c, ·)
        | _ => none
      match split with
      | some (c, dc) =>
        match solveIn E locals (s'.addHyp (Atom.truth c)) depth budget frozen spare lineE eline with
        | (some pt, budget) =>
          match solveIn E locals (s'.addHyp (.same c (.bool false))) depth budget frozen spare lineE eline with
          | (some pf, budget) => (some (wrap (wrapE (.boolCases c dc pt pf))), budget)
          | (none, budget) => (none, budget)
        | (none, budget) => (none, budget)
      -- what is known where they first differ may already decide the goal
      | none => ((close E s' K' s'.goal).map fun d => wrap (wrapE (.close d)), budget)
    | none => (none, budget)
  match viaExt with
  | (some p, budget) => (some p, budget)
  | (none, budget) =>
  if budget == 0 then (none, 0) else
    if depth == 0 then (none, budget) else
    let goal := (K.norm (goalTerm s.goal)).1
    -- the goal's stuck places first, then the hypotheses'
    -- a loop whose lemma is proven is unrolled last: what its lemma says is read first
    let read := E.loops.filter fun fn => E.unrolling != some fn &&
      (E.localLoops.contains fn || E.guarded.any fun (f, k, _) => f == fn && k < E.known.length)
    let truths := K.truths.map fun (i, p) => ((K.without i).norm p).1
    let (now, later) := candidates K s.vars 3 (goal :: truths) read E.unrolling E.loops E.contracted E.throughLemmas E.holding
    let cuts := dedupCuts (now ++ later)
    -- the first place a split can be made, and no other: backtracking over every candidate is
    -- exponential in the depth. a variable of a datatype first: once every one is a constructor,
    -- bit-blasting reads the tests
    -- a field of a recursive case is what an induction hypothesis speaks about: splitting it again
    -- only nests the terms deeper
    let cuts := cuts.filter fun c => match c with
      | .data x => !frozen.contains x
      | _ => true
    let datas := cuts.filter fun c => c matches .data _
    -- a value only a branch not yet taken answers is named with the first test that reads it, or last
    let named := (if E.holding then dedupCuts now else cuts).filter Cut.isName
    let waiting := if E.holding then (cuts.filter Cut.isName).filter (fun c => !named.any (·.sameName c)) else []
    let splittable := (datas.filterMap fun c => match c with
      | .data x => some x
      | _ => none).eraseDups
    -- an integer `if` is an atom bit-blasting cannot see into, so its condition goes first, unless
    -- splitting a datatype it reads decides it: then every case computes
    let fresh := nextVar arrived locals
    let decides := fun (c : Term) (x : Nat) => Id.run do
      let some (.data d) := s.vars.lookup x | return false
      let some D := E.P.datatypes[d]? | return false
      let names := freshFields E.P d fresh
      return (D.ctors.zip names).zipIdx.all fun ((C, ns), i) =>
        let σ := fun j => if j == x then some (Term.ctor d i (fieldVars ns C.fields)) else none
        ({ K with eager := true }.norm (c.subst σ)).1 matches .bool _
    -- a value a contracted call answers that splitting a variable computes is no value to name: the
    -- split leaves a constructor in every case, where naming it first hides what the variable decides
    let computes := fun (t : Term) (x : Nat) => Id.run do
      let some (.data d) := s.vars.lookup x | return false
      let some D := E.P.datatypes[d]? | return false
      let names := freshFields E.P d fresh
      return (D.ctors.zip names).zipIdx.all fun ((C, ns), i) =>
        let σ := fun j => if j == x then some (Term.ctor d i (fieldVars ns C.fields)) else none
        ({ K with eager := true }.norm (t.subst σ)).1 matches .ctor ..
    let named := named.filter fun c => match c with
      | .name t => !splittable.any fun x => !t.varsIn (· != x) && computes t x
      | _ => true
    let blockingIn := fun (t : Term) => (valueConds E.loops t).filterMap fun c =>
      if c matches .bool _ then none
      else if c.closedFields && !splittable.any (fun x => !c.varsIn (· != x) && decides c x) then some (Cut.bool c)
      else none
    -- what the goal chooses as it stands, its calls folded, before what an unfolded callee chooses: a
    -- test of a callee's answer decides with one split what its body's tests decide with several
    let blocking := blockingIn goal ++ blockingIn ({ K with eager := true }.norm goal).1
    -- a recursive datatype split is an induction step, which goes after every test in sight: a test
    -- decides a case, while a split only nests the terms deeper
    let recursive := fun (c : Cut) => match c with
      | .data x => match s.vars.lookup x with
        | some (.data d) => (E.P.datatypes[d]?.map fun D => D.ctors.any (·.fields.contains (.data d))).getD false
        | _ => false
      | _ => false
    -- a value a contracted call answers before the tests that read it: once it is a constructor, they compute
    -- a signed dividend's sign before the tests that read its division: once known, they are linear
    -- a test of the goal's own the facts decide, spelled another way (`n <= i` where `i < n` is known), before
    -- a value is named: its split leaves one case, and the goal reads on
    let contradicts := fun (a : Atom) =>
      let s' := s.addHyp a
      (closeCheaply E s' (learnHyp { K with memo := freshMemo s' } a s.hyps.length) (Atom.truth (.bool false))).isSome
    let settled := if named.isEmpty || spare == 0 then [] else
      ((blockingIn ({ K with eager := true }.norm goal).1).take 2).filter fun c => match c with
        | .bool c => contradicts (Atom.truth c) || contradicts (.same c (.bool false))
        | _ => false
    let reading := fun (cs : List Cut) => if waiting.isEmpty then cs else cs.flatMap fun c => match c with
      | .bool c => (waiting.filter fun w => match w with
          | .name t => t.holds c
          | _ => false) ++ [.bool c]
      | _ => [c]
    let cuts := (settled ++ named ++ cuts.filter Cut.isSign ++ reading blocking ++ datas.filter (!recursive ·) ++
      reading (cuts.filter fun c => c matches .bool _) ++ waiting ++ datas.filter recursive).map Cut.asBool
    -- a test already among the hypotheses, either way, was split or learned before: again is a loop
    -- a test of what the loop a lemma relating its calls is about answers at the lemma's own values is
    -- decided by unrolling a round, which is read first
    let ofRound := fun (c : Term) => E.unrolling.any fun fn => (appsOf [fn] c).any fun call => match call with
      | .app _ _ args => args.all (· matches .var ..)
      | _ => false
    let cuts := cuts.filter fun c => match c with
      | .bool c => !c.sameAs goal && !ofRound c && !s.hyps.any (fun h => h.sameAs (Atom.truth c) || h.sameAs (.same c (.bool false)))
      | .name t => !s.hyps.any fun h => match h with
        | .same u _ => u.sameAs t
        | _ => false
      | _ => true
    -- a test the facts already decide splits nothing: one of its cases closes at once, and the node
    -- it leaves costs as much as any other
    let usable : Option (Cut × Option Deriv) := cuts.findSome? fun cut =>
      match cut with
      | .bool c => if (K.norm c).1 matches .bool _ then none else (K.defined? c).map fun dc => (cut, some dc)
      | .data _ => some (cut, none)
      -- a value the facts already give as a constructor, spelled another way
      | .name t => if (K.norm t).1 matches .ctor .. then none else (K.defined? t).map fun dt => (cut, some dt)
      | .sign _ => none
    match usable with
    | some (Cut.bool c, some dc) =>
      let sT := s.addHyp (Atom.truth c)
      let sF := s.addHyp (.same c (.bool false))
      -- a case that closes at once, a contradiction or a branch that answers the goal directly, is
      -- closed here: such a split does not multiply the search, so it draws on `spare` rather than
      -- depth. spare runs out too: past it a function unfolding into itself would grow without end
      -- the kit here and the one fact the case adds, rather than every hypothesis learned again
      let shut := fun (s' : Sequent) (a : Atom) =>
        (closeCheaply E s' (learnHyp { K with memo := freshMemo s' } a s.hyps.length) s'.goal).map Proof.close
      let decided : Option (Bool × Proof) := if spare == 0 then none else
        match shut sF (.same c (.bool false)) with
        | some pf => some (true, pf)
        | none => (shut sT (Atom.truth c)).map (false, ·)
      match decided with
      | some (true, pf) =>
        match solveIn E locals sT depth budget frozen (spare - 1) line eline with
        | (some pt, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | some (false, pt) =>
        match solveIn E locals sF depth budget frozen (spare - 1) line eline with
        | (some pf, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | none =>
      let before := budget
      match solveIn E locals sT (depth - 1) budget frozen spare line eline with
      | (some pt, budget) =>
        -- a case that took one node closed as it stood, which multiplies nothing either
        let leaf := E.holding && spare > 0 && budget + 1 == before
        match solveIn E locals sF (if leaf then depth else depth - 1) budget frozen (if leaf then spare - 1 else spare) line eline with
        | (some pf, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | (none, budget) => (none, budget)
    | some (Cut.data x, _) =>
      let split : Option (List (Sequent × List Local × Term) × Nat × List (List Nat)) := do
        let d ← match s.vars.lookup x with
          | some (.data d) => some d
          | _ => none
        let fresh := freshFields E.P d (nextVar arrived locals)
        let cases ← splitCases E locals arrived x [] fresh
        some (cases, d, fresh)
      match split with
      | some (cases, d, fresh) =>
        let recursive := (cases.zip fresh).flatMap fun ((caseSeq, _, _), names) =>
          names.filter fun n => caseSeq.vars.lookup n == some (.data d)
        let (proofs, budget) := cases.foldl (fun (acc : Option (List Proof) × Nat) (caseSeq, caseLocals, _) =>
          match acc with
          | (some done, budget) =>
            match solveIn E caseLocals caseSeq (depth - 1) budget (frozen ++ recursive) spare with
            | (some p, budget) => (some (done ++ [p]), budget)
            | (none, budget) => (none, budget)
          | (none, budget) => (none, budget)) (some [], budget)
        ((proofs.map fun ps => .split x [] fresh ps), budget)
      | none => (none, budget)
    | some (Cut.name t, some dt) =>
      -- the value held in a fresh variable, then split: each case has the term as its constructor
      let named : Option (List (Sequent × List Local × Term) × List (List Nat) × Nat) := do
        let d ← match tyOf t with
          | .data d => some d
          | _ => none
        let z := nextVar s locals
        let s' := nameBody s t z (.data d)
        let fresh := freshFields E.P d (z + 1)
        let cases ← splitCases E locals s' z [] fresh
        some (cases, fresh, z)
      match named with
      | some (cases, fresh, z) =>
        let (proofs, budget) := cases.foldl (fun (acc : Option (List Proof) × Nat) (caseSeq, caseLocals, _) =>
          match acc with
          | (some done, budget) =>
            match solveIn E caseLocals caseSeq (depth - 1) budget frozen spare with
            | (some p, budget) => (some (done ++ [p]), budget)
            | (none, budget) => (none, budget)
          | (none, budget) => (none, budget)) (some [], budget)
        ((proofs.map fun ps => wrap (.name t z dt (.split z [] fresh ps))), budget)
      | none => (none, budget)
    | _ => (none, budget)

-- `spare`: how many one-sided splits a path may take beyond `depth`. a totality search takes none: it
-- unfolds the function it is about, and a deeper unfolding of a remainder or a product is a much
-- harder circuit for bit-blasting
def solve (E : Scope) (locals : List Local) (s : Sequent) (depth : Nat) (spare : Nat := depth) : Option Proof :=
  (solveIn E locals s depth 48 [] spare).1

-- every occurrence of `a` in a term put as `b`
partial def _root_.EchoKernel.Term.replace (t a b : Term) : Term :=
  if t.sameAs a then b else
  match t with
  | .ctor d c args => .ctor d c (args.map (·.replace a b))
  | .app f ty args => .app f ty (args.map (·.replace a b))
  | .match ty x arms => .match ty (x.replace a b) (arms.map (·.replace a b))
  | .ite c x y => .ite (c.replace a b) (x.replace a b) (y.replace a b)
  | .un op ty aty x => .un op ty aty (x.replace a b)
  | .bin op ty aty x y => .bin op ty aty (x.replace a b) (y.replace a b)
  | t => t

-- fresh variables for `vars` from `start`, a struct split into its fields as `splitProducts` splits a law's:
-- the variables, what each of `vars` reads as, and the next fresh id
def freshSplit (P : Program) (vars : List (Nat × Ty)) (start : Nat) : List (Nat × Ty) × List (Nat × Term) × Nat :=
  let rec one : Nat → Ty → Nat → List (Nat × Ty) × Term × Nat
    | fuel + 1, ty@(.data d), n =>
      match P.datatypes[d]? with
      | some { ctors := [C], .. } =>
        if C.fields.contains (.data d) then ([(n, ty)], .var n ty, n + 1) else
        let (vs, ts, n) := C.fields.foldl (fun (vs, ts, n) fty =>
          let (v, t, n) := one fuel fty n
          (vs ++ v, ts ++ [t], n)) ([], [], n)
        (vs, .ctor d 0 ts, n)
      | _ => ([(n, ty)], .var n ty, n + 1)
    | _, ty, n => ([(n, ty)], .var n ty, n + 1)
  vars.foldl (fun (vs, σ, n) (i, ty) =>
    let (v, t, n) := one 8 ty n
    (vs ++ v, σ ++ [(i, t)], n)) ([], [], start)

-- local `j`, an induction's hypothesis, with its claim's wrappers unfolded until a call of `fn` shows:
-- a lemma over fresh variables, shown from the hypothesis at them, so its claim is found at a call of `fn`
def viewOfLocal (E : Scope) (s : Sequent) (locals : List Local) (j fn : Nat) : Option Sequent × Option Proof := Id.run do
  let some L := locals[j]? | return (none, none)
  let IH := L.seq
  let start := nextVar s locals
  let fresh := IH.vars.zipIdx.map fun ((_, ty), n) => (start + n, ty)
  let args := fresh.map fun (i, ty) => Term.var i ty
  let ρ := substOfList (namesOf IH.vars) args
  let hyps := IH.hyps.map (·.subst ρ)
  let .same cur (.bool true) := IH.goal.subst ρ | return (none, none)
  let mut cur := cur
  let mut d := Deriv.lemma (E.known.length + j) args (args.map .leaf)
    ((List.range hyps.length).map fun i => .hyp (s.hyps.length + i))
  for _ in List.range 4 do
    if let some call := (appsOf [fn] cur).head? then
      let plain := (some { vars := fresh, hyps, goal := Atom.truth cur }, some (.close d))
      -- read as it normalizes with the call defined, which its claim being true shows: an accessor is the
      -- field it reads, and the call of `fn` stands as it is
      let some path := strictPath call cur | return plain
      let dDef := path.foldl (fun d j => Deriv.strict d j) (.definedOfSame d (.leaf (.bool true)))
      let sv : Sequent := { vars := s.vars ++ fresh, hyps := s.hyps ++ hyps ++ [Atom.defined call], goal := Atom.truth cur }
      let K := { kitOf E sv with heldFns := [fn], eager := true }
      let (cur', dn) := K.norm cur
      let some dn := dn | return plain
      if (appsOf [fn] cur').isEmpty then return plain
      return (some { vars := fresh, hyps, goal := Atom.truth cur' },
        some (.cut (Atom.defined call) dDef (.close (.trans (.symm dn) d))))
    let .app g ty xs := cur | return (none, none)
    let some F := E.P.functions[g]? | return (none, none)
    let some body := F.body | return (none, none)
    if g == fn || body.mentions g then return (none, none)
    let sv : Sequent := { vars := s.vars ++ fresh, hyps := s.hyps ++ hyps, goal := Atom.truth cur }
    let some ds := xs.mapM (kitOf E sv).defined? | return (none, none)
    d := .trans (.symm (.unfold g ty xs ds)) d
    cur := body.subst (substOfList (namesOf F.params) xs)
  return (none, none)

-- the induction hypothesis's premises at each call of `fn` a loop's body makes: what its lemma assumes so
-- a round can read the hypothesis there, the smaller measure among them. none where a call does not bind
-- every variable of the hypothesis
def premisesAtCalls (view : Sequent) (fn : Nat) (body : Term) : Option (List Atom) :=
  (dedupTerms (appsOf [fn] body)).foldlM (fun acc call => do
    let σ ← (callBindings view call).head?
    let args ← (namesOf view.vars).mapM (List.lookup · σ)
    let ρ := substOfList (namesOf view.vars) args
    some (view.hyps.foldl (fun acc h => let h := h.subst ρ; if acc.any (·.sameAs h) then acc else acc ++ [h]) acc)) []

-- inside an induction on a law's measure, the lemma of a loop that calls back into what the law is about:
-- over its own fresh variables, with the hypothesis's premises at the loop's calls of the function, proven
-- by the loop's own induction, the hypothesis read at those calls. two statements by one induction: the
-- law's body then reads the lemma at the loop's call, and the hypothesis at every call of the function.
-- a loop whose lemma was proven alone needs none
def mutualLoops (E : Scope) (locals : List Local) (s : Sequent) : Scope × List Local × Sequent × (Proof → Proof) := Id.run do
  let j := locals.length - 1
  let some IH := locals[j]? | return (E, locals, s, id)
  if !IH.measure then return (E, locals, s, id)
  let mut E := E
  let mut locals := locals
  let mut wrap : Proof → Proof := id
  -- the hypothesis read at the calls of each function, once: its lemma's index and the sequent
  let mut views : List (Nat × Nat × Sequent) := []
  for (g, lawG, measures) in E.loopLemmas do
    if E.guarded.any (·.1 == g) then continue
    let some G := E.P.functions[g]? | continue
    let some gBody := G.body | continue
    -- the functions the loop calls that call it back
    let callees := ((dedupTerms (appsOf ((List.range E.P.functions.length).filter (· != g)) gBody)).filterMap fun c =>
      match c with
      | .app f _ _ => match E.P.functions[f]? with
        | some F => if (F.body.map (·.mentions g)).getD false then some f else none
        | none => none
      | _ => none).eraseDups
    for f in callees do
      if (views.lookup f).isNone then
        let (some Lv, some pv) := viewOfLocal E s locals j f | continue
        let w := wrap
        views := views ++ [(f, E.known.length + locals.length, Lv)]
        E := { E with guarded := E.guarded ++ [(f, E.known.length + locals.length, Lv)] }
        locals := locals ++ [{ seq := Lv }]
        wrap := fun p => w (.lemma Lv pv p)
      let some (_, Lv) := views.lookup f | continue
      -- the loop's lemma over fresh variables, a struct split as the law's are, so its calls read as the
      -- hypothesis's do
      let (vars, σ, _) := freshSplit E.P G.params (nextVar s locals)
      let ρ := fun i => σ.lookup i
      let some extra := premisesAtCalls Lv f (gBody.subst ρ) | continue
      -- each read as it normalizes: an accessor the law's measure calls is the field it reads
      let K0 := kitOf E { vars := s.vars ++ vars, hyps := [], goal := Atom.truth (.bool true) }
      let extra := extra.map fun h => match h with
        | .same p (.bool true) => Atom.truth (K0.norm p).1
        | h => h
      let hyps := lawG.premises.map (Atom.truth ∘ (·.subst ρ)) ++ extra
      let hyps := hyps.foldl (fun acc h => if acc.any (·.sameAs h) then acc else acc ++ [h]) []
      let L : Sequent := { vars := vars, hyps := hyps, goal := Atom.truth (lawG.claim.subst ρ) }
      let sL : Sequent := { vars := s.vars ++ L.vars, hyps := s.hyps ++ L.hyps, goal := L.goal }
      let proof := measures.findSome? fun m => do
        -- the function's calls in a round are read through the hypothesis: kept as they stand, and what one
        -- answers named and split, as a contracted call's is
        let EL := { E with staged := some g, contracted := E.contracted ++ [f], throughLemmas := E.throughLemmas ++ [f] }
        let (E', body, localsI, wrapI) ← induction EL locals sL (m.subst ρ) (namesOf L.vars) (some g)
        wrapI <$> (solveIn E' localsI body E.depth 48 [] E.depth).1
      let some pL := proof | continue
      let w := wrap
      E := { E with guarded := E.guarded ++ [(g, E.known.length + locals.length, L)], localLoops := E.localLoops ++ [g] }
      locals := locals ++ [{ seq := L }]
      wrap := fun p => w (.lemma L pL p)
  if views.isEmpty then return (E, locals, s, wrap)
  -- the law's own call of each function read once, the claim's wrappers unfolded to reach it, and every
  -- other call of it read only through the hypothesis: the goal so changed is a lemma of its own, which
  -- the law's goal follows from by the unfoldings
  let .same claim (.bool true) := s.goal | return (E, locals, s, wrap)
  let K := kitOf E s
  let fns := views.map (·.1)
  let mut cur := claim
  let mut back : Deriv → Option Deriv := some
  for _ in List.range 4 do
    if !(appsOf fns cur).isEmpty then break
    let .app w ty xs := cur | break
    let some F := E.P.functions[w]? | break
    let some body := F.body | break
    if body.mentions w then break
    let some ds := xs.mapM K.defined? | break
    let b := back
    back := fun d => b (.trans (.unfold w ty xs ds) d)
    cur := body.subst (substOfList (namesOf F.params) xs)
  let some call@(.app f ty xs) := (appsOf fns cur).head? | return (E, locals, s, wrap)
  let some F := E.P.functions[f]? | return (E, locals, s, wrap)
  let some body := F.body | return (E, locals, s, wrap)
  let some ds := xs.mapM K.defined? | return (E, locals, s, wrap)
  let z := nextVar s locals
  let template := cur.replace call (.var z ty)
  let unfolded := template.subst (single z (body.subst (substOfList (namesOf F.params) xs)))
  -- read as it normalizes, the functions read through a lemma kept as they stand
  let KG := { kitOf E s with eager := true, heldFns := fns ++ E.contracted }
  let (normal, dRead) := KG.norm unfolded
  let G : Sequent := { vars := [], hyps := [], goal := Atom.truth normal }
  let dLemma := Deriv.lemma (E.known.length + locals.length) [] [] []
  let dG := Deriv.rewrite z (Atom.truth template) (.unfold f ty xs ds) (match dRead with
    | some dn => .trans dn dLemma
    | none => dLemma)
  let some dClaim := back dG | return (E, locals, s, wrap)
  let w := wrap
  return ({ E with throughLemmas := E.throughLemmas ++ fns, contracted := E.contracted ++ fns }, locals,
    { s with goal := G.goal }, fun p => w (.lemma G p (.close dClaim)))

-- `s` with each equation between two sequences or structs read as `true` is defined, indices kept: what is
-- known of a value by its own name is then not rewritten into what else it equals. none where there are none
def withoutDataEquations (s : Sequent) : Option Sequent :=
  let equates := fun (a : Atom) => match a with
    | .same (.bin .eq _ (.data _) _ _) (.bool true) => true
    | _ => false
  if s.hyps.any equates then some { s with hyps := s.hyps.map fun h => if equates h then Atom.defined (.bool true) else h }
  else none

-- what a hint says, read against the law it is for
structure Reading where
  -- the law's own parameters
  params : List (Nat × Ty)
  -- what the splits so far put in place of a variable
  σ : List (Nat × Term) := []
  -- the hypotheses an applied lemma cut in, by index
  cut : List Nat := []

def Reading.term (R : Reading) (K : Kit) (e : SExp) : Option Term :=
  match Wire.term e with
  | .ok t => some (K.norm (t.subst (fun i => R.σ.lookup i))).1
  | .error _ => none

-- the same as the step writes it, nothing normalized
def Reading.written (R : Reading) (e : SExp) : Option (List Term) :=
  match e with
  | .list xs => xs.mapM fun x => match Wire.term x with
    | .ok t => some (t.subst fun i => R.σ.lookup i)
    | .error _ => none
  | _ => none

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
      | .ok t => if t.sameAs (.var i ty) then none else some i
      | .error _ => some i
    here ++ generalized params x rest
  | .list xs => xs.flatMap (generalized params x)
  | _ => []

-- the fields a variable sits at inside a value a split built, outermost first, with each one's sort
partial def fieldPath (t : Term) (v : Nat) : Option (List (Ty × Nat)) :=
  match t with
  | .var i _ => if i == v then some [] else none
  | .ctor _ _ args => args.zipIdx.findSome? fun (a, k) => (fieldPath a v).map ((tyOf a, k) :: ·)
  | _ => none

-- where a hint stopped being followed: the continuation taken at each step from the hint's root, and
-- what was not shown at the step it reached. a branch's end keeps the sequent it was not shown in
structure Leaf where
  E : Scope
  R : Reading
  locals : List Local
  s : Sequent

structure Stop where
  path : List Nat := []
  -- goal, premise, smaller, defined, shown, split, blocked or read
  what : String
  index : Nat := 0
  leaf : Option Leaf := none

instance : Inhabited Stop := ⟨{ what := "read" }⟩

def Stop.under (i : Nat) (st : Stop) : Stop := { st with path := i :: st.path }

-- the hypotheses `s'` has beyond `s`, which applying a lemma cut in
def Reading.cutIn (R : Reading) (s s' : Sequent) : Reading :=
  { R with cut := R.cut ++ List.range' s.hyps.length (s'.hyps.length - s.hyps.length) }

-- `s` with the hypotheses an applied lemma cut in read as `true` is defined, the indices of the rest
-- kept. none where there are none
def Reading.masked (R : Reading) (s : Sequent) : Option Sequent :=
  if R.cut.isEmpty then none
  else some { s with hyps := s.hyps.zipIdx.map (fun (h, i) => if R.cut.contains i then Atom.defined (.bool true) else h) }

-- an assertion shown without the lemmas the proof cut in: a step about other terms rarely needs
-- them, and normalizing and bit-blasting read every one. what it finds is checked where they are
def narrowProve (E : Scope) (R : Reading) (locals : List Local) (s : Sequent) (t : Term) : Option Deriv := do
  let sM ← R.masked s
  let d ← (kitOf E sM).prove t
  match checkDeriv ⟨E.P, s.vars, s.hyps, E.known ++ locals.map (·.seq), #[]⟩ d with
  | some got => if got.sameAs (Atom.truth t) then some d else none
  | none => none

-- the same for its contradiction where it is false, searched by splitting
def narrowly (E : Scope) (R : Reading) (locals : List Local) (sF : Sequent) : Option Proof := do
  let p ← match sF.goal with
    | .same p (.bool true) => some p
    | _ => none
  let masked ← R.masked { sF with goal := Atom.truth (.bool false) }
  let q ← solve E locals masked E.depth
  let pf ← fromFalse E.P sF.vars p q
  if checkProof E.P E.known (locals.map (·.seq)) sF pf then some pf else none

-- `a` as a hypothesis already states it, word for word: nothing to normalize
def stated? (s : Sequent) (a : Atom) : Option Deriv :=
  (s.hyps.findIdx? (·.sameAs a)).map Deriv.hyp

-- `p` from what the facts say of the calls it names, each kept as it stands: read through their bodies the
-- same facts may be about something else
def provenByName (E : Scope) (s : Sequent) (p : Term) : Option Deriv :=
  let named := (appsOf (List.range E.P.functions.length) p).filterMap fun t => match t with
    | .app f _ _ => some f
    | _ => none
  if named.isEmpty then none
  else ({ kitOf { E with throughLemmas := E.throughLemmas ++ named.eraseDups } s with bits := false }).prove p

-- a lemma applied, its premises shown here, and its claim cut into the hypotheses. what the model's lemmas
-- say of its arguments first: that a shorter sequence is shorter is a fact about the call that made it
def applyLemma (E : Scope) (locals : List Local) (s : Sequent) (k : Nat) (L : Sequent) (args : List Term) :
    Option (Sequent × (Proof → Proof)) := do
  let (s, wrapG) := useGuardedAll E s 4 args (onlyExtra := true)
  let K := kitOf E s
  let ds ← args.mapM K.defined?
  let σ := substOfList (namesOf L.vars) args
  let near := (withoutDataEquations s).map (kitOf E)
  let prems ← L.hyps.mapM fun h => stated? s (h.subst σ) <|> match h.subst σ with
    | .same p (.bool true) => (near.bind (·.prove p)) <|> K.prove p <|> provenByName E s p
    | _ => none
  let a := L.goal.subst σ
  let _ := locals
  some (s.addHyp a, fun p => wrapG (.cut a (.lemma k args ds prems) p))

-- a lemma applied at arguments that call recursive functions, each such call kept as the step names it: what
-- the proof said of the call is then found by its name, where unfolding it would hide what it is about.
-- only what is stated or linear shows a premise, so a step this does not carry costs little
def applyAsWritten (E : Scope) (s : Sequent) (k : Nat) (L : Sequent) (args : List Term) :
    Option (Sequent × (Proof → Proof)) := do
  let recursive := (List.range E.P.functions.length).filter fun f =>
    ((E.P.functions[f]?.bind (·.body)).map (·.mentions f)).getD false
  let named := (args.flatMap (appsOf recursive)).filterMap fun t => match t with
    | .app f _ _ => some f
    | _ => none
  if named.isEmpty then none
  let E := { E with throughLemmas := E.throughLemmas ++ named.eraseDups }
  let (s, wrapG) := useGuardedAll E s 4 args (onlyExtra := true)
  let K := { kitOf E ((withoutDataEquations s).getD s) with bits := false }
  let ds ← args.mapM K.defined?
  let σ := substOfList (namesOf L.vars) args
  let prems ← L.hyps.mapM fun h => stated? s (h.subst σ) <|> match h.subst σ with
    | .same p (.bool true) => K.prove p
    | _ => none
  let a := L.goal.subst σ
  some (s.addHyp a, fun p => wrapG (.cut a (.lemma k args ds prems) p))

-- why a lemma does not apply here: the first premise not shown, else an argument not shown defined
def unshown (E : Scope) (s : Sequent) (L : Sequent) (args : List Term) : Stop :=
  let (s, _) := useGuardedAll E s 4 args (onlyExtra := true)
  let K := kitOf E s
  let σ := substOfList (namesOf L.vars) args
  let open_ := L.hyps.zipIdx.find? fun (h, _) => match h.subst σ with
    | .same p (.bool true) => (K.prove p).isNone
    | _ => true
  match open_ with
  | some (_, k) => { what := "premise", index := k }
  | none => { what := "defined" }

-- the test of an `if`-shaped premise not shown: in each of its cases the premise may follow
def premiseTest (E : Scope) (s : Sequent) (L : Sequent) (args : List Term) :
    Option (Term × Deriv × Sequent × (Proof → Proof)) :=
  let (s, wrapG) := useGuardedAll E s 4 args (onlyExtra := true)
  let K := kitOf E s
  let σ := substOfList (namesOf L.vars) args
  let found := L.hyps.findSome? fun h => match h.subst σ with
    | .same p (.bool true) =>
      if (K.prove p).isSome then none else
      match (K.norm p).1 with
      | .ite c _ _ =>
        if c matches .bool _ then none
        else if s.hyps.any (fun h => h.sameAs (Atom.truth c) || h.sameAs (.same c (.bool false))) then none
        else (K.defined? c).map (c, ·)
      | _ => none
    | _ => none
  found.map fun (c, dc) => (c, dc, s, wrapG)

-- the same scope with every contracted call's body read as well as its laws
def bodies (E : Scope) : Scope := { E with holding := false }

-- `a` as the goal of a search of its own, which splits on the tests it makes: a lemma of this proof's
def shownAside (E : Scope) (locals : List Local) (s : Sequent) (a : Atom) :
    Option (List Local × Sequent × (Proof → Proof)) := do
  let s' := { s with goal := a }
  let shown ← solve E locals s' E.depth <|> (if E.holding then solve (bodies E) locals s' E.depth else none)
  let L : Sequent := { vars := [], hyps := [], goal := a }
  let use := Deriv.lemma (E.known.length + locals.length) [] [] []
  some (locals ++ [{ seq := L }], s.addHyp a, fun p => .lemma L shown (.cut a use p))

-- the first premise not known here, shown aside
def premiseAside (E : Scope) (locals : List Local) (s : Sequent) (L : Sequent) (args : List Term) :
    Option (List Local × Sequent × (Proof → Proof)) := do
  let st := unshown E s L args
  if st.what != "premise" then none
  let h ← L.hyps[st.index]?
  let p ← match h.subst (substOfList (namesOf L.vars) args) with
    | .same p (.bool true) => some p
    | _ => none
  let _ ← (kitOf E s).defined? p
  let (locals', s', wrap) ← shownAside E locals s (Atom.truth p)
  -- known now, or the law would be tried here again and again
  if ((kitOf E s').prove p).isNone then none
  some (locals', s', wrap)

-- the first test the evaluation of `c` makes, its calls read as their bodies, where nothing here decides it
def firstTest (K : Kit) (c : Term) : Option (Term × Deriv) :=
  let rec first : Term → Option Term
    | .ite c _ _ => first c <|> some c
    | .bin _ _ _ a b => first a <|> first b
    | .un _ _ _ a => first a
    | _ => none
  (first ({ K with eager := true, folded := [] }.norm c).1).bind fun g => (K.defined? g).map (g, ·)

partial def follow (E : Scope) (R : Reading) (locals : List Local) (s : Sequent) (hint : SExp) :
    Except Stop Proof := do
  -- each step followed, a case a premise is shown in included, spends: past the law's steps it broke off
  if !spendMany s 1 then throw { what := "spent" }
  let K := kitOf E s
  -- an argument is read as the step names it, not as what the facts say it equals
  let KR := match withoutDataEquations s with
    | some s' => kitOf E s'
    | none => K
  -- a stop that keeps the sequent it was reached in, for echoc to say what was known there
  let here := fun (st : Stop) => { st with leaf := some { E, R, locals, s } }
  match hint with
  | .atom "done" =>
    -- a step that states the claim leaves nothing to search for
    if let some d := stated? s s.goal then return .close d
    -- nor one that follows from what the steps said of the calls it names
    if let some d := (match s.goal with
      | .same p (.bool true) => provenByName E s p
      | _ => none) then return .close d
    match solve E locals s E.depth with
    | some p => pure p
    | none =>
      -- a gap the kept calls' laws did not close, searched again with their bodies read as well
      match (if E.holding then solve (bodies E) locals s E.depth else none) with
      | some p => pure p
      | none =>
        if stepsSpent s then throw { what := "spent" }
        throw { what := "goal", leaf := some { E := bodies E, R, locals, s } }
  | .list [.atom "use", k, args, rest] => do
    let some k := (Wire.nat k).toOption | throw { what := "read" }
    -- a law the checker did not take is not there to apply
    let some idx := E.index.lookup k | throw { what := "blocked" }
    let some L := E.known[idx]? | throw { what := "blocked" }
    let written := (R.written args).bind (applyAsWritten E s idx L)
    let some args := R.terms KR args | throw { what := "read" }
    match written <|> applyLemma E locals s idx L args <|> (if E.holding then applyLemma (bodies E) locals s idx L args else none) with
    | some (s', wrap) => wrap <$> (follow E (R.cutIn s s') locals s' rest).mapError (·.under 0)
    | none =>
      -- a premise that holds case by case: the law is applied in each case of its test
      let some (c, dc, s, wrapG) := premiseTest E s L args | do
        let some (locals', s', wrap) := premiseAside E locals s L args | throw (here (unshown E s L args))
        return wrap (← follow E (R.cutIn s s') locals' s' hint)
      let pt ← follow E R locals (s.addHyp (Atom.truth c)) hint
      let pf ← follow E R locals (s.addHyp (.same c (.bool false))) hint
      pure (wrapG (.boolCases c dc pt pf))
  -- one of the law's own assumptions, after everything else it may use
  | .list [.atom "assumed", j, args, rest] => do
    let some j := (Wire.nat j).toOption | throw { what := "read" }
    let idx := E.assumedFrom + j
    let some L := E.known[idx]? | throw { what := "blocked" }
    let some args := R.terms KR args | throw { what := "read" }
    match applyLemma E locals s idx L args <|> (if E.holding then applyLemma (bodies E) locals s idx L args else none) with
    | some (s', wrap) => wrap <$> (follow E (R.cutIn s s') locals s' rest).mapError (·.under 0)
    | none =>
      -- a premise that holds case by case: the law is applied in each case of its test
      let some (c, dc, s, wrapG) := premiseTest E s L args | do
        let some (locals', s', wrap) := premiseAside E locals s L args | throw (here (unshown E s L args))
        return wrap (← follow E (R.cutIn s s') locals' s' hint)
      let pt ← follow E R locals (s.addHyp (Atom.truth c)) hint
      let pf ← follow E R locals (s.addHyp (.same c (.bool false))) hint
      pure (wrapG (.boolCases c dc pt pf))
  | .list [.atom "self", .list args, rest] => do
    let some args := args.mapM (R.term KR) | throw { what := "read" }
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
    let some (L, j) := found | throw (here { what := "smaller" })
    -- a variable a split put in place of a parameter is that field of the argument
    let ihArgs := L.seq.vars.filterMap fun (i, _) =>
      ((R.params.zip args).find? (·.1.1 == i)).map (·.2) <|>
        (R.params.zip args).findSome? fun ((p, pty), a) =>
          (fieldPath ((Term.var p pty).subst (fun j => R.σ.lookup j)) i).map fun path =>
            path.foldl (fun t (fty, k) => Term.match fty t [.field 0 k fty]) a
    match applyLemma E locals s (E.known.length + j) L.seq ihArgs with
    | some (s', wrap) => wrap <$> (follow E (R.cutIn s s') locals s' rest).mapError (·.under 0)
    | none =>
      -- an induction's own hypothesis is its last: that the measure is smaller
      let st := unshown E s L.seq ihArgs
      throw (here (if L.measure && st.what == "premise" && st.index + 1 == L.seq.hyps.length then { what := "smaller" } else st))
  | .list [.atom "induct", m, rest] => do
    let some m := R.term K m | throw { what := "read" }
    -- the law's parameters as the splits so far read them: a struct's fields are generalized with it
    let images := R.params.map fun (i, ty) => (Term.var i ty).subst (fun j => R.σ.lookup j)
    let gen := (s.vars.map (·.1)).filter fun v => images.any fun t => !t.varsIn (· != v)
    let some (E', body, locals', wrap) := induction E locals s m gen none | throw { what := "defined" }
    let (E', locals', body, wrapM) := mutualLoops E' locals' body
    (fun p => wrap (wrapM p)) <$> (follow E' R locals' body rest).mapError (·.under 0)
  | .list [.atom "assert", t, rest] => do
    let some t := R.term K t | throw { what := "read" }
    let sF := s.addHyp (.same t (.bool false))
    -- without the lemmas the proof cut in first: a fact about other terms, then a contradiction where
    -- it is false
    let narrow := (narrowProve E R locals s t).map Sum.inl <|> (do
      let dt ← K.defined? t
      let pf ← narrowly E R locals sF
      pure (Sum.inr (dt, pf)))
    let shown := narrow <|> (K.prove t <|> (if E.holding then (kitOf (bodies E) s).prove t else none)).map Sum.inl
    match shown with
    | some (.inl d) =>
      let a := Atom.truth t
      (Proof.cut a d) <$> (follow E R locals (s.addHyp a) rest).mapError (·.under 0)
    | some (.inr (dt, pf)) =>
      let pt ← (follow E R locals (s.addHyp (Atom.truth t)) rest).mapError (·.under 0)
      pure (.boolCases t dt pt pf)
    | none => do
      let some dt := K.defined? t | throw (here { what := "defined" })
      -- an assertion says it holds here: where it is false, the facts here contradict each other
      let contradicted := do
        let _ ← solve E locals { sF with goal := Atom.truth (.bool false) } E.depth
        solve E locals sF E.depth
      if let some pf := contradicted then
        let pt ← (follow E R locals (s.addHyp (Atom.truth t)) rest).mapError (·.under 0)
        return .boolCases t dt pt pf
      let some (locals', s', wrap) := shownAside E locals s (Atom.truth t) | throw (here { what := "shown" })
      wrap <$> (follow E R locals' s' rest).mapError (·.under 0)
  | .list [.atom "if", c, whenTrue, whenFalse] => do
    let some c := R.term K c | throw { what := "read" }
    let some dc := K.defined? c | do
      -- a test with a value only where one it makes first holds: each case of that one goes on alone
      let some (g, dg) := firstTest K c | throw (here { what := "defined" })
      let pt ← follow E R locals (s.addHyp (Atom.truth g)) hint
      let pf ← follow E R locals (s.addHyp (.same g (.bool false))) hint
      return .boolCases g dg pt pf
    let pt ← (follow E R locals (s.addHyp (Atom.truth c)) whenTrue).mapError (·.under 0)
    let pf ← (follow E R locals (s.addHyp (.same c (.bool false))) whenFalse).mapError (·.under 1)
    pure (.boolCases c dc pt pf)
  | .list (.atom "match" :: subject :: arms) => do
    let some x := (match R.term K subject with
      | some (.var x (.data _)) => some x
      | _ => none) | throw { what := "split" }
    let some d := (match s.vars.lookup x with
      | some (.data d) => some d
      | _ => none) | throw { what := "split" }
    let gen := (arms.flatMap (generalized R.params x)).eraseDups
    let fresh := freshFields E.P d (nextVar s locals)
    let some cases := splitCases E locals s x gen fresh | throw { what := "split" }
    if cases.length != arms.length then throw { what := "split" }
    let proofs ← ((cases.zip arms).zipIdx).mapM fun (((caseSeq, caseLocals, built), arm), i) =>
      match arm with
      | .list [_, armHint] =>
        (follow E { R with σ := (x, built) :: R.σ.map (fun (i, t) => (i, t.subst (single x built))) }
          caseLocals caseSeq armHint).mapError (·.under i)
      | _ => throw { what := "read" }
    pure (.split x gen fresh proofs)
  | _ => throw { what := "read" }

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

-- a law that says what a lemma proven already does, its premises among the law's own: shown by it. one
-- relating two calls of a function would otherwise rewrite each into the other
def restated (E : Scope) (law : Law) : Option Proof :=
  let s := law.sequent
  let sameAtom := fun (a b : Atom) => match a, b with
    | .same t u, .same t' u' => t.sameAs t' && u.sameAs u'
    | .defined t, .defined t' => t.sameAs t'
    | _, _ => false
  E.guarded.findSome? fun (_, k, L) => do
    let names := namesOf L.vars
    let σ ← match L.goal, s.goal with
      | .same p (.bool true), .same t (.bool true) => matchPat names [] p t
      | _, _ => none
    let args ← names.mapM (List.lookup · σ)
    if !args.all (· matches .var ..) then none
    let prems ← L.hyps.mapM fun h => (s.hyps.findIdx? (sameAtom (h.subst (substOfList names args)))).map Deriv.hyp
    some (.close (.lemma k args (args.map .leaf) prems))

-- a law's certificate, by following its hint: a proof body is taken as written, each step shown where
-- it stands and only the gaps between them searched for. where it is not, the step it stopped at
def certify (E : Scope) (law : Law) (hint : SExp) : Except Stop Proof :=
  if let some proof := restated E law then .ok proof else
  let (s, R, wrap) := splitProducts E { params := law.params } law.sequent
  -- a step that failed once the steps were spent failed for that reason, whatever it was looking for
  (wrap <$> follow E R [] s hint).mapError fun st => if stepsSpent st.path then { st with what := "spent", leaf := none } else st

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
      wrap <$> solve E' locals body 2 0
    | _ => none
  -- with every other parameter as it is, then with any: a recursion may hand each on changed
  let byField := fun (any : Bool) => F.params.findSome? fun (x, ty) =>
    match ty with
    | .data d =>
      let others := if any then (namesOf s.vars).filter (· != x) else []
      let fresh := freshFields E.P d (s.maxVar + 1)
      match splitCases E [] s x others fresh with
      | some cases =>
        match cases.mapM (fun (caseSeq, caseLocals, _) =>
            -- a hypothesis over any parameters is read at each call, as a lemma is
            let ihs := caseLocals.zipIdx.filterMap fun (L, j) =>
              if L.seq.vars.isEmpty then none else some (fn, E.known.length + j, L.seq)
            solve { E with guarded := E.guarded ++ ihs } caseLocals caseSeq 2 0) with
        | some proofs => some (.split x others fresh proofs)
        | none => none
      | none => none
    | _ => none
  byField false <|> (if F.params.length > 1 then byField true else none) <|> byMeasure ()

-- each stage of loop `fn` proven so far, read at the loop's own parameters where its premises hold:
-- what a round keeps of the invariants they state, known before anything is split
def useStages (E : Scope) (fn : Nat) (s : Sequent) : Sequent × (Proof → Proof) :=
  (E.stages.filter (·.1 == fn)).foldl (fun (s, wrap) (_, k, L) =>
    if s.hyps.any (·.sameAs L.goal) then (s, wrap) else
    let K := kitOf E s
    let args := L.vars.map fun (i, ty) => Term.var i ty
    let found : Option Deriv := do
      let ds ← args.mapM K.defined?
      let prems ← L.hyps.mapM fun h => match h with
        | .same p (.bool true) => K.prove p
        | _ => none
      some (Deriv.lemma k args ds prems)
    match found with
    | some d => (s.addHyp L.goal, fun p => wrap (.cut L.goal d p))
    | none => (s, wrap)) (s, id)

-- a round's paths taken one at a time: each `if` the goal chooses by is split before anything else is
-- tried, so a path's end is shown under the tests that reach it rather than bit-blasted with them. an
-- `if` whose other side is `false` is a conjunction, which the search shows side by side
partial def alongPaths (E : Scope) (s : Sequent) (depth : Nat) : Option Proof :=
  let K := kitOf E s
  let leaf := fun (_ : Unit) => (solveIn E [] s E.depth 48 [] E.depth).1
  match (K.norm (goalTerm s.goal)).1 with
  | .ite c _ b =>
    if depth == 0 || b matches .bool false || (K.norm c).1 matches .bool _ then leaf () else
    match K.defined? c with
    | some dc => do
      let pt ← alongPaths E (s.addHyp (Atom.truth c)) (depth - 1)
      let pf ← alongPaths E (s.addHyp (.same c (.bool false))) (depth - 1)
      some (.boolCases c dc pt pf)
    | none => leaf ()
  | _ => leaf ()

-- how many tests of a round are split before its path's end is searched
def k_roundTests : Nat := 16

-- a stage of a loop: that a round, from its invariants up to this one, starts the next round with
-- this one holding. one round and no induction, the stages before it known
def stageProof (E : Scope) (law : Law) (fn : Nat) : Option Proof :=
  let (s, wrap) := useStages E fn law.sequent
  wrap <$> alongPaths E s k_roundTests

-- a loop's lemma: by induction on the first of echoc's measures that gets there, or on none. what its
-- stages say is known in the step, so a round's invariants hold where the next one starts
def loopProof (E : Scope) (law : Law) (fn : Nat) (measures : List Term) : Option Proof :=
  let s := law.sequent
  -- a lemma relating several calls of the loop unrolls each once, and splits each one's tests on its own:
  -- its hypothesis is about the next round of all of them
  let calls := max 1 (dedupTerms (appsOf [fn] law.claim)).length
  let E := if calls > 1 then { E with unrolling := some fn } else E
  let depth := E.depth * calls
  let E := if calls > 1 then E else { E with staged := some fn }
  let search := fun E' locals body => (solveIn E' locals body depth (48 * calls) [] depth).1
  let byMeasure := measures.findSome? fun m => do
    let (E', body, locals, wrap) ← induction E [] s m (namesOf s.vars) (some fn)
    wrap <$> search E' locals body
  byMeasure <|> search E [] s

end EchoKernel.Builder
