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
  -- the function each loop was read as
  loops : List Nat := []
  -- the loop a lemma relating several of its calls is about: its induction is over one round of each,
  -- so each is unrolled even where a proven lemma of the loop could be read instead
  unrolling : Option Nat := none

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
      | (p', some d) => if K.facts.any (·.1.beq p') then K else K.recordLearned (K.learn p' (.trans (.symm d) (.hyp i))) i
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

-- `same p true` from `same false true`: whatever follows from a contradiction
def exFalso (E : Scope) (s : Sequent) (K : Kit) (p : Term) (bits : Bool := true) : Option Deriv := do
  let dFalse ← contradiction E s K bits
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

-- `close` without bit-blasting: what normalizing and the linear rule show, cheap enough to ask of both
-- cases of every split
def closeCheaply (E : Scope) (s : Sequent) (K : Kit) : Atom → Option Deriv
  | .same p (.bool true) =>
    let (p', d) := K.norm p
    let d := d.getD (.refl p)
    match p' with
    | .bool true => some d
    | _ => ((K.linProveAtoms p').map (.trans d)) <|> exFalso E s K p false
  | _ => none

inductive Cut where
  | bool (c : Term)
  | data (x : Nat)

-- the cuts in sight, and after them those only a loop unrolled shows
abbrev Cuts := List Cut × List Cut

def Cuts.join (xs : List Cuts) : Cuts := (xs.flatMap (·.1), xs.flatMap (·.2))

-- where evaluation is stuck, in the order a strict evaluation reaches it
-- what unrolling a loop in `read` shows comes second; `seen`: arguments already scanned. `unrolling`:
-- the loop a lemma by induction is about, whose call one step on is the hypothesis's and comes second
partial def candidates (K : Kit) (vars : List (Nat × Ty)) (depth : Nat) (t : Term) (read : List Nat := [])
    (seen : List Term := []) (unrolling : Option Nat := none) : Cuts :=
  if seen.any (·.beq t) then ([], []) else
  let go := fun (u : Term) => candidates K vars depth u read seen unrolling
  match t with
  | .ite c a b =>
    let here := if c matches .bool _ then [] else if c.scoped 0 then [Cut.bool c] else []
    Cuts.join [go c, (here, []), go a, go b]
  | .match _ s _ =>
    match s with
    | .var x (.data _) => if vars.any (·.1 == x) then ([Cut.data x], []) else ([], [])
    | _ => go s
  | .app fn _ args =>
    let inner := Cuts.join (args.map go)
    match K.P.functions[fn]? with
    | some F =>
      match F.body with
      | some body =>
        if depth == 0 then inner else
        let unfolded := ({ K with eager := true, normal := args }.norm (body.subst (substOfList (namesOf F.params) args))).1
        let (now, later) := candidates K vars (depth - 1) unfolded read (args ++ seen) unrolling
        -- a loop whose lemma is proven is read through the lemma: unrolled, it only nests deeper. an
        -- induction hypothesis is no such lemma, its own proof unrolling the call once
        let stepped := unrolling == some fn && !args.all (· matches .var ..)
        if body.mentions fn && (read.contains fn || stepped) then (inner.1, inner.2 ++ now ++ later)
        else (inner.1 ++ now, inner.2 ++ later)
      | none => inner
    | none => inner
  | .ctor _ _ args => Cuts.join (args.map go)
  | .un _ _ _ a => go a
  | .bin op _ aty a b =>
    -- two values of a datatype compared: splitting a variable of it decides the comparison
    let here := match op, aty, a, b with
      | .eq, .data _, .var x _, _ | .eq, .data _, _, .var x _ => if vars.any (·.1 == x) then [Cut.data x] else []
      | _, _, _, _ => []
    Cuts.join [go a, go b, (here, [])]
  | _ => ([], [])

-- each cut once, where it first appears
def dedupCuts (cuts : List Cut) : List Cut :=
  cuts.foldl (fun acc c =>
    let dup := acc.any fun d => match c, d with
      | .bool x, .bool y => x.beq y
      | .data x, .data y => x == y
      | _, _ => false
    if dup then acc else acc ++ [c]) []

def goalTerm : Atom → Term
  | .same p _ => p
  | .defined t => t

-- the conditions of every `if` in a term that chooses a value rather than a truth. one inside a
-- condition comes first, since the condition decides nothing until it does; a condition comes before
-- its branches', so a test that already decides itself is not split in every branch below it
partial def valueConds : Term → List Term
  | .ite c a b => valueConds c ++ (if tyOf a == .bool then [] else [c]) ++ valueConds a ++ valueConds b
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
      | .defined t => K.defined? t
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

-- every subterm, outermost first
partial def subtermsOf (t : Term) : List Term :=
  t :: match t with
    | .ctor _ _ args | .app _ _ args => args.flatMap subtermsOf
    | .match _ s arms => subtermsOf s ++ arms.flatMap subtermsOf
    | .ite c a b => subtermsOf c ++ subtermsOf a ++ subtermsOf b
    | .un _ _ _ a => subtermsOf a
    | .bin _ _ _ a b => subtermsOf a ++ subtermsOf b
    | _ => []

-- `pat` read as `t`, binding the variables in `free` as it goes and reading every other one through `σ`
mutual
  partial def matchPat (free : List Nat) (σ : List (Nat × Term)) (pat t : Term) : Option (List (Nat × Term)) :=
    match pat, t with
    | .var i _, _ =>
      if !free.contains i then (if (pat.subst (fun j => σ.lookup j)).beq t then some σ else none) else
      match σ.lookup i with
      | some u => if u.beq t then some σ else none
      | none => some (σ ++ [(i, t)])
    | .app f _ args, .app g _ targs => if f == g then matchPats free σ args targs else none
    | .ctor d c args, .ctor d' c' targs => if d == d' && c == c' then matchPats free σ args targs else none
    | .bin op ty aty a b, .bin op' ty' aty' a' b' =>
      if op == op' && ty == ty' && aty == aty' then matchPats free σ [a, b] [a', b'] else none
    | _, _ => if (pat.subst (fun j => σ.lookup j)).beq t then some σ else none

  partial def matchPats (free : List Nat) (σ : List (Nat × Term)) : List Term → List Term → Option (List (Nat × Term))
    | [], [] => some σ
    | p :: ps, t :: ts => matchPat free σ p t >>= fun σ => matchPats free σ ps ts
    | _, _ => none
end

-- a lemma's arguments at a call in sight. the lemma's own call of the function, read as this one,
-- binds what it names; a lemma whose claim does not call it takes the arguments in order. a variable
-- still free is bound where the claim's left side reads as a term in sight, then where a premise
-- reads as a truth in hand
def lemmaArguments (L : Sequent) (call : Term) (sight truths : List Term) : List (List Term) :=
  let names := namesOf L.vars
  let starts : List (List (Nat × Term)) := match call with
    | .app fn _ args =>
      match appsOf [fn] (goalTerm L.goal) with
      | [] => [names.zip args]
      | pats => pats.filterMap fun pat => matchPat names [] pat call
    | _ => []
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

-- the claim of a lemma about a function, a loop's or an induction hypothesis, at each call of it in
-- sight where its premises hold: what the call is known to answer
-- `onlyExtra`: the calls in `extra` alone, as a law's arguments are where its premises are shown
-- also the premises a loop's lemma was not shown at, for the next round to read the calls in
def useGuarded (E : Scope) (s : Sequent) (extra : List Term := []) (onlyExtra : Bool := false) :
    Sequent × (Proof → Proof) × List Term :=
  let lemmas := E.guarded.filter fun (_, _, L) => !L.isTotality
  if lemmas.isEmpty then (s, id, []) else
  let K := { kitOf E s with eager := true }
  -- an argument a law is applied at, read as the calls it unfolds to
  let given := extra.map (K.norm · |>.1)
  let terms := if onlyExtra then given else (K.norm (goalTerm s.goal)).1 :: K.truths.map (fun (_, p) => (K.norm p).1) ++ given
  let calls := dedupTerms (terms.flatMap (appsOf (lemmas.map (·.1))))
  -- only a lemma with variables of its own reads the terms in sight
  let sight := if lemmas.any (fun (fn, _, L) => (namesOf L.vars).length > (match K.P.functions[fn]? with
      | some F => F.params.length
      | none => 0)) then dedupTerms (terms.flatMap subtermsOf) else []
  let truths := dedupTerms (K.truths.map (·.2) ++ K.truths.map (fun (_, p) => (K.norm p).1))
  -- the kit is the sequent's: built again only once a lemma was added
  let (s, wrap, _, unshown) := calls.foldl (fun (s, wrap, K, unshown) call =>
    match call with
    | .app fn _ _ =>
      (lemmas.filter (·.1 == fn)).foldl (fun (s, wrap, K, unshown) (_, k, L) =>
        (lemmaArguments L call sight truths).foldl (fun (s, wrap, K, unshown) args =>
          let σ := substOfList (namesOf L.vars) args
          let a := L.goal.subst σ
          if s.hyps.any (·.beq a) then (s, wrap, K, unshown) else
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
            let s' := (s.addHyp defined).addHyp a
            (s', fun p => wrap (.cut defined dDef (.cut a lemma p)), kitOf E s', unshown)
          | none =>
            -- a loop's premise is not in sight, so what the theory says of the calls in it is not either
            let premises := if E.loops.contains fn then L.hyps.filterMap (fun h => match h.subst σ with
              | .same p (.bool true) => some p
              | _ => none) else []
            (s, wrap, K, unshown ++ premises)) (s, wrap, K, unshown)) (s, wrap, K, unshown)
    | _ => (s, wrap, K, unshown)) (s, id, kitOf E s, [])
  (s, wrap, dedupTerms unshown)

-- again while it learns something: what one call is known to answer may show the premises of a lemma
-- at the call around it, or rewrite the term into one a lemma speaks of. a loop's premise not shown is
-- read in the next round, where what the theory says of its calls may show it
def useGuardedAll (E : Scope) (s : Sequent) (fuel : Nat) (extra : List Term := []) (onlyExtra : Bool := false) :
    Sequent × (Proof → Proof) :=
  match fuel with
  | 0 => (s, id)
  | fuel + 1 =>
    let (s', wrap, unshown) := useGuarded E s extra onlyExtra
    let fresh := unshown.filter fun p => !extra.any (·.beq p)
    if s'.hyps.length == s.hyps.length && fresh.isEmpty then (s', wrap) else
    let (s'', wrap') := useGuardedAll E s' fuel (extra ++ fresh) onlyExtra
    (s'', fun p => wrap (wrap' p))

-- where two sequences in a term are compared, the index where they first differ: the call that
-- extensionality reads them through
def mismatchCalls (E : Scope) (t : Term) : List Term :=
  dedupTerms ((subtermsOf t).filterMap fun u => match u with
    | .bin .eq .bool (.data d) x y =>
      if x.beq y then none else
      (E.seqs.find? (·.1 == d)).map fun (_, mm, w) =>
        Term.app mm (.int w false) [x, y, .int (.int w false) 0]
    | _ => none)

-- a sequence equality nothing else closed, read element by element: what the theory says at its mismatch
def extensional (E : Scope) (s : Sequent) (goal : Term) : Option (Sequent × (Proof → Proof)) :=
  match mismatchCalls E goal with
  | [] => none
  | calls =>
    let (s', wrap) := useGuardedAll E s 4 calls
    if s'.hyps.length == s.hyps.length then none else some (s', wrap)

-- the one argument two calls differ at, when it is an integer
def differsAtIndex (a b : Term) : Option (Nat × Term × Term) :=
  match a, b with
  | .app f ty xs, .app g ty' ys =>
    if f != g || !(ty == ty') || xs.length != ys.length then none else
    match ((xs.zip ys).zipIdx.filter fun ((x, y), _) => !x.beq y) with
    | [((x, y), j)] => if tyOf x matches .int .. then some (j, x, y) else none
    | _ => none
  | _, _ => none

-- a call in the goal and another of the same function whose index the linear rule shows equal are one
-- value: a hypothesis, so bit-blasting reads them as one atom and normalizing the goal's as the other
def congruentCalls (E : Scope) (s : Sequent) (K : Kit) : Sequent × (Proof → Proof) :=
  let calls := fun (t : Term) => (subtermsOf t).filter (· matches .app ..)
  let goal := (K.norm (goalTerm s.goal)).1
  let sight := dedupTerms ((goal :: K.truths.map fun (i, p) => ((K.without i).norm p).1).flatMap calls)
  let pairs := (dedupTerms (calls goal)).flatMap fun a =>
    sight.filterMap fun b => (differsAtIndex a b).map fun (j, x, y) => (a, b, j, x, y)
  (pairs.take 16).foldl (fun (s, wrap) (a, b, j, x, y) =>
    let claim := Term.bin .eq .bool (tyOf a) a b
    if s.hyps.any fun h => h.beq (Atom.truth claim) || h.beq (Atom.truth (.bin .eq .bool (tyOf a) b a)) then (s, wrap) else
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

-- every truth with its calls unfolded, for bit-blasting, then the goal the same way
def eagerly (E : Scope) (s : Sequent) : Option Proof :=
  let K := kitWithout E s none true
  let (s', wrap) := s.hyps.zipIdx.foldl (fun (acc : Sequent × (Proof → Proof)) (h, i) =>
    let (t, w) := acc
    match h with
    | .same p (.bool true) =>
      -- under the others: under its own rule it is only `true`
      match (K.without i).norm p with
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
    (frozen : List Nat := []) (spare : Nat := 0) : Option Proof × Nat :=
  if budget == 0 then (none, 0) else
  let budget := budget - 1
  -- what a split takes apart: every case learns again what is learned below, and a fact learned here
  -- would be a premise of the induction hypothesis, which then asks for it at the field
  let arrived := s
  let (s, wrapNeg) := negatedTruths s
  let (s, wrapIH) := useLocals E locals s
  let (s, wrapG) := useGuardedAll E s 4
  let K := kitOf E s
  let (s', wrapC) := congruentCalls E s K
  let (s, K) := if s'.hyps.length == s.hyps.length then (s, K) else (s', kitOf E s')
  let wrap := fun p => wrapNeg (wrapIH (wrapG (wrapC p)))
  match close E s K s.goal with
  | some d => (some (wrap (.close d)), budget)
  | none =>
  match eagerly E s with
  | some p => (some (wrap p), budget)
  | none =>
  -- the goal is now whether the elements agree where the sequences first differ, if they do within
  -- their length: that test is the split. where that fails the search goes on as it would have
  let viaExt : Option Proof × Nat := match extensional E s (K.norm (goalTerm s.goal)).1 with
    | some (s', wrapE) =>
      let K' := kitOf E s'
      let split := match (K'.norm (goalTerm s'.goal)).1 with
        | .ite c _ _ => (K'.defined? c).map (c, ·)
        | _ => none
      match split with
      | some (c, dc) =>
        match solveIn E locals (s'.addHyp (Atom.truth c)) depth budget frozen spare with
        | (some pt, budget) =>
          match solveIn E locals (s'.addHyp (.same c (.bool false))) depth budget frozen spare with
          | (some pf, budget) => (some (wrap (wrapE (.boolCases c dc pt pf))), budget)
          | (none, budget) => (none, budget)
        | (none, budget) => (none, budget)
      | none => (none, budget)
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
      E.guarded.any fun (f, k, _) => f == fn && k < E.known.length
    let truths := K.truths.map fun (i, p) => ((K.without i).norm p).1
    let (now, later) := Cuts.join ((goal :: truths).map (candidates K s.vars 3 · read (unrolling := E.unrolling)))
    let cuts := dedupCuts (now ++ later)
    -- the first place a split can be made, and no other: backtracking over every candidate is
    -- exponential in the depth. a variable of a datatype first: once every one is a constructor,
    -- bit-blasting reads the tests
    -- a field of a recursive case is what an induction hypothesis speaks about: splitting it again
    -- only nests the terms deeper
    let cuts := cuts.filter fun c => match c with
      | .data x => !frozen.contains x
      | .bool _ => true
    let datas := cuts.filter fun c => c matches .data _
    let splittable := (datas.filterMap fun c => match c with
      | .data x => some x
      | .bool _ => none).eraseDups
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
    let blocking := (valueConds ({ K with eager := true }.norm goal).1).filterMap fun c =>
      if c matches .bool _ then none
      else if c.scoped 0 && !splittable.any (fun x => !c.varsIn (· != x) && decides c x) then some (Cut.bool c)
      else none
    -- a recursive datatype split is an induction step, which goes after every test in sight: a test
    -- decides a case, while a split only nests the terms deeper
    let recursive := fun (c : Cut) => match c with
      | .data x => match s.vars.lookup x with
        | some (.data d) => (E.P.datatypes[d]?.map fun D => D.ctors.any (·.fields.contains (.data d))).getD false
        | _ => false
      | .bool _ => false
    let cuts := blocking ++ datas.filter (!recursive ·) ++ (cuts.filter fun c => c matches .bool _) ++ datas.filter recursive
    -- a test already among the hypotheses, either way, was split or learned before: again is a loop
    let cuts := cuts.filter fun c => match c with
      | .bool c => !s.hyps.any (fun h => h.beq (Atom.truth c) || h.beq (.same c (.bool false)))
      | .data _ => true
    let usable : Option (Cut × Option Deriv) := cuts.findSome? fun cut =>
      match cut with
      | .bool c => (K.defined? c).map fun dc => (cut, some dc)
      | .data _ => some (cut, none)
    match usable with
    | some (Cut.bool c, some dc) =>
      let sT := s.addHyp (Atom.truth c)
      let sF := s.addHyp (.same c (.bool false))
      -- a case that closes at once, a contradiction or a branch that answers the goal directly, is
      -- closed here: such a split does not multiply the search, so it draws on `spare` rather than
      -- depth. spare runs out too: past it a function unfolding into itself would grow without end
      -- the kit here and the one fact the case adds, rather than every hypothesis learned again
      let shut := fun (s' : Sequent) (a : Atom) =>
        (closeCheaply E s' (learnHyp K a s.hyps.length) s'.goal).map Proof.close
      let decided : Option (Bool × Proof) := if spare == 0 then none else
        match shut sF (.same c (.bool false)) with
        | some pf => some (true, pf)
        | none => (shut sT (Atom.truth c)).map (false, ·)
      match decided with
      | some (true, pf) =>
        match solveIn E locals sT depth budget frozen (spare - 1) with
        | (some pt, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | some (false, pt) =>
        match solveIn E locals sF depth budget frozen (spare - 1) with
        | (some pf, budget) => (some (wrap (.boolCases c dc pt pf)), budget)
        | (none, budget) => (none, budget)
      | none =>
      match solveIn E locals sT (depth - 1) budget frozen spare with
      | (some pt, budget) =>
        match solveIn E locals sF (depth - 1) budget frozen spare with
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
    | _ => (none, budget)

-- `spare`: how many one-sided splits a path may take beyond `depth`. a totality search takes none: it
-- unfolds the function it is about, and a deeper unfolding of a remainder or a product is a much
-- harder circuit for bit-blasting
def solve (E : Scope) (locals : List Local) (s : Sequent) (depth : Nat) (spare : Nat := depth) : Option Proof :=
  (solveIn E locals s depth 48 [] spare).1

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

-- a lemma applied, its premises shown here, and its claim cut into the hypotheses. what the model's lemmas
-- say of its arguments first: that a shorter sequence is shorter is a fact about the call that made it
def applyLemma (E : Scope) (locals : List Local) (s : Sequent) (k : Nat) (L : Sequent) (args : List Term) :
    Option (Sequent × (Proof → Proof)) := do
  let (s, wrapG) := useGuardedAll E s 4 args (onlyExtra := true)
  let K := kitOf E s
  let ds ← args.mapM K.defined?
  let σ := substOfList (namesOf L.vars) args
  let prems ← L.hyps.mapM fun h => match h.subst σ with
    | .same p (.bool true) => K.prove p
    | _ => none
  let a := L.goal.subst σ
  let _ := locals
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
        else if s.hyps.any (fun h => h.beq (Atom.truth c) || h.beq (.same c (.bool false))) then none
        else (K.defined? c).map (c, ·)
      | _ => none
    | _ => none
  found.map fun (c, dc) => (c, dc, s, wrapG)

partial def follow (E : Scope) (R : Reading) (locals : List Local) (s : Sequent) (hint : SExp) :
    Except Stop Proof := do
  let K := kitOf E s
  match hint with
  | .atom "done" =>
    match solve E locals s E.depth with
    | some p => pure p
    | none => throw { what := "goal", leaf := some { E, R, locals, s } }
  | .list [.atom "use", k, args, rest] => do
    let some k := (Wire.nat k).toOption | throw { what := "read" }
    -- a law the checker did not take is not there to apply
    let some idx := E.index.lookup k | throw { what := "blocked" }
    let some L := E.known[idx]? | throw { what := "blocked" }
    let some args := R.terms K args | throw { what := "read" }
    match applyLemma E locals s idx L args with
    | some (s', wrap) => wrap <$> (follow E R locals s' rest).mapError (·.under 0)
    | none =>
      -- a premise that holds case by case: the law is applied in each case of its test
      let some (c, dc, s, wrapG) := premiseTest E s L args | throw (unshown E s L args)
      let pt ← follow E R locals (s.addHyp (Atom.truth c)) hint
      let pf ← follow E R locals (s.addHyp (.same c (.bool false))) hint
      pure (wrapG (.boolCases c dc pt pf))
  | .list [.atom "self", .list args, rest] => do
    let some args := args.mapM (R.term K) | throw { what := "read" }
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
    let some (L, j) := found | throw { what := "smaller" }
    let ihArgs := L.seq.vars.filterMap fun (i, _) =>
      (R.params.zip args).find? (·.1.1 == i) |>.map (·.2)
    match applyLemma E locals s (E.known.length + j) L.seq ihArgs with
    | some (s', wrap) => wrap <$> (follow E R locals s' rest).mapError (·.under 0)
    | none =>
      -- an induction's own hypothesis is its last: that the measure is smaller
      let st := unshown E s L.seq ihArgs
      throw (if L.measure && st.what == "premise" && st.index + 1 == L.seq.hyps.length then { what := "smaller" } else st)
  | .list [.atom "induct", m, rest] => do
    let some m := R.term K m | throw { what := "read" }
    let gen := (R.params.map (·.1)).filter fun i => s.vars.any (·.1 == i)
    let some (E', body, locals', wrap) := induction E locals s m gen none | throw { what := "defined" }
    wrap <$> (follow E' R locals' body rest).mapError (·.under 0)
  | .list [.atom "assert", t, rest] => do
    let some t := R.term K t | throw { what := "read" }
    match K.prove t with
    | some d =>
      let a := Atom.truth t
      (Proof.cut a d) <$> (follow E R locals (s.addHyp a) rest).mapError (·.under 0)
    | none => do
      let some dt := K.defined? t | throw { what := "defined" }
      -- an assertion says it holds here: where it is false, the facts here contradict each other
      let sF := s.addHyp (.same t (.bool false))
      let some _ := solve E locals { sF with goal := Atom.truth (.bool false) } E.depth | throw { what := "shown" }
      let some pf := solve E locals sF E.depth | throw { what := "shown" }
      let pt ← (follow E R locals (s.addHyp (Atom.truth t)) rest).mapError (·.under 0)
      pure (.boolCases t dt pt pf)
  | .list [.atom "if", c, whenTrue, whenFalse] => do
    let some c := R.term K c | throw { what := "read" }
    let some dc := K.defined? c | throw { what := "defined" }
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

-- a law's certificate, by following its hint: a proof body is taken as written, each step shown where
-- it stands and only the gaps between them searched for. where it is not, the step it stopped at
def certify (E : Scope) (law : Law) (hint : SExp) : Except Stop Proof :=
  let (s, R, wrap) := splitProducts E { params := law.params } law.sequent
  wrap <$> follow E R [] s hint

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
            solve E caseLocals caseSeq 2 0) with
        | some proofs => some (.split x [] fresh proofs)
        | none => none
      | none => none
    | _ => none) <|> byMeasure ()

-- a loop's lemma: by induction on the first of echoc's measures that gets there, or on none
def loopProof (E : Scope) (law : Law) (fn : Nat) (measures : List Term) : Option Proof :=
  let s := law.sequent
  -- a lemma relating several calls of the loop unrolls each once, and splits each one's tests on its own:
  -- its hypothesis is about the next round of all of them
  let calls := max 1 (dedupTerms (appsOf [fn] law.claim)).length
  let E := if calls > 1 then { E with unrolling := some fn } else E
  let depth := E.depth * calls
  let search := fun E' locals body => (solveIn E' locals body depth (48 * calls) [] depth).1
  let byMeasure := measures.findSome? fun m => do
    let (E', body, locals, wrap) ← induction E [] s m (namesOf s.vars) (some fn)
    wrap <$> search E' locals body
  byMeasure <|> search E [] s

end EchoKernel.Builder
