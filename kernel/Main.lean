import EchoKernel
import EchoKernel.Builder.Search
import EchoKernel.Builder.Cert
import EchoKernel.Builder.Explain

/-
echo-checker: echoc's statement on stdin, a verdict per law on stdout.

  check   one line per law, `<index> proven` or `<index> unproven`. with `--certificates`, a proven
          line carries its certificate. a `(certificate INDEX PROOF)` line in the input is offered
          for that law instead of building one, and `<index> why REASON` names the first step of one
          that does not check; a `(cached INDEX PROOF)` line is used when it
          checks and a certificate is built when it does not. a `(refute INDEX (VALUE...))` line
          adds `<index> refuted` when those values break the law, and builds it no certificate; `(witness INDEX (VALUE...))`
          adds `<index> witnessed` when they make its premises true. a `(domain FN (PREMISE...))` line
          asks the builder for the lemma that FN has a value wherever those premises hold over its
          parameters: checked like any law, then used to show its calls defined. an
          `(invariant FN (PREMISE...) CLAIM (MEASURE...))` line asks for the lemma that CLAIM holds
          wherever the premises do, by induction on one of the measures: a loop's function, its
          invariants and where it ends. checked like any law, then used at every call. the lemma
          lines are proven in the order domains, invariants, and N counts them in that order: a `(cached-lemma N PROOF)` line offers the
          Nth a certificate, used when it checks; with `--certificates`, `lemma N PROOF` names the
          one each took, and `lemma N unproven` one whose search ended without one: an
          `(unproven-lemma N)` line, echoc's record of that answer from this checker, skips the search. a `(sequence SHAPE)` line names a sequence's datatype and the functions
          echoc minted over it: every fact of the sequence theory about them is taken without a search,
          checked as `Proof.theory`. where the search of a law ends without a certificate,
          `<index> stopped (PATH) WHAT N` names the step of its hint it stopped at, by the continuation
          taken at each step before it, and what was not shown there: an `(explain INDEX (COND...))`
          line gives the conditions that keep the law defined, and at the end of a branch the first
          not shown is `defined N`. a `(vacuous INDEX)` line adds `<index> vacuous` once the checker
          takes a proof that the law's premises never all hold
  eval    one line per `(eval TERM)` entry: the value Core gives the closed term, or `undefined`

every `proven` and `vacuous` comes from `checkEach`, whose soundness theorem is `checkEach_sound`, every `refuted`
from `refutes` (`refutes_sound`) and every `witnessed` from `witnesses` (`witnesses_sound`). the statement
is what `Wire.problem` read, never something the builder or a certificate wrote
-/

open EchoKernel EchoKernel.Builder EchoKernel.Wire

-- the certificates offered from outside, the closed terms to evaluate and the assignments to try
structure Extra where
  certificates : List (Nat × SExp) := []
  cached : List (Nat × SExp) := []
  evals : List SExp := []
  refutations : List (Nat × SExp) := []
  witnesses : List (Nat × SExp) := []
  domains : List (Nat × SExp) := []
  invariants : List (Nat × SExp × SExp × SExp) := []
  lemmas : List (Nat × SExp) := []
  unproven : List Nat := []
  sequences : List SeqShape := []
  explains : List (Nat × SExp) := []
  vacuous : List Nat := []

def extraKinds : List String :=
  ["certificate", "cached", "eval", "refute", "witness", "domain", "invariant", "cached-lemma", "unproven-lemma", "sequence",
    "explain", "vacuous"]

def extras (text : String) : Extra :=
  (text.splitOn "\n").foldl (fun x line =>
    match read line with
    | .ok [.list [.atom "certificate", i, proof]] =>
      match nat i with
      | .ok i => { x with certificates := x.certificates ++ [(i, proof)] }
      | .error _ => x
    | .ok [.list [.atom "cached", i, proof]] =>
      match nat i with
      | .ok i => { x with cached := x.cached ++ [(i, proof)] }
      | .error _ => x
    | .ok [.list [.atom "refute", i, vals]] =>
      match nat i with
      | .ok i => { x with refutations := x.refutations ++ [(i, vals)] }
      | .error _ => x
    | .ok [.list [.atom "witness", i, vals]] =>
      match nat i with
      | .ok i => { x with witnesses := x.witnesses ++ [(i, vals)] }
      | .error _ => x
    | .ok [.list [.atom "domain", fn, premises]] =>
      match nat fn with
      | .ok fn => { x with domains := x.domains ++ [(fn, premises)] }
      | .error _ => x
    | .ok [.list [.atom "invariant", fn, premises, claim, measures]] =>
      match nat fn with
      | .ok fn => { x with invariants := x.invariants ++ [(fn, premises, claim, measures)] }
      | .error _ => x
    | .ok [.list [.atom "cached-lemma", n, proof]] =>
      match nat n with
      | .ok n => { x with lemmas := x.lemmas ++ [(n, proof)] }
      | .error _ => x
    | .ok [.list [.atom "unproven-lemma", n]] =>
      match nat n with
      | .ok n => { x with unproven := x.unproven ++ [n] }
      | .error _ => x
    | .ok [.list [.atom "sequence", sh]] =>
      match shapeIn sh with
      | .ok sh => { x with sequences := x.sequences ++ [sh] }
      | .error _ => x
    | .ok [.list [.atom "eval", t]] => { x with evals := x.evals ++ [t] }
    | .ok [.list [.atom "explain", i, conds]] =>
      match nat i with
      | .ok i => { x with explains := x.explains ++ [(i, conds)] }
      | .error _ => x
    | .ok [.list [.atom "vacuous", i]] =>
      match nat i with
      | .ok i => { x with vacuous := x.vacuous ++ [i] }
      | .error _ => x
    | _ => x) {}

-- the statement without the lines only `extras` reads
def statementOnly (text : String) : String :=
  "\n".intercalate ((text.splitOn "\n").filter fun line =>
    match read line with
    | .ok [.list (.atom kind :: _)] => !extraKinds.contains kind
    | _ => true)

-- a value as `valueOut` writes it. what it reads is only ever tried, never trusted
partial def valueIn : SExp → Except String Value
  | .atom "true" => return .bool true
  | .atom "false" => return .bool false
  | .list (c :: fields) => return .data (← nat c) (← fields.mapM valueIn)
  | e => return .int (← nat e)

partial def valueOut : Value → String
  | .bool b => if b then "true" else "false"
  | .int n => toString n
  | .data c fs => "(" ++ " ".intercalate (toString c :: fs.map valueOut) ++ ")"

structure Built where
  items : List (Law × Proof) := []
  -- the statement's index of each item, none for a lemma the builder added
  tags : List (Option Nat) := []
  env : Scope
  -- the checker's verdict on each item so far, and what later items may use
  progress : Progress

-- checks one item and adds it to what later items may use when the checker takes it
-- `guard` names a function the law says is defined wherever its premises hold
def Built.push (B : Built) (axioms : List Law) (law : Law) (proof : Proof) (tag : Option Nat) (total : Option Nat)
    (guard : Option Nat := none) : Built × Bool :=
  let progress := B.progress.step B.env.P axioms law proof
  let ok := progress.verdicts.getLast? == some true
  let index := B.progress.known.length
  let totals := match total with
    | some fn => B.env.totals ++ [(fn, index)]
    | none => B.env.totals
  let guarded := match guard with
    | some fn => B.env.guarded ++ [(fn, index, law.sequent)]
    | none => B.env.guarded
  let indices := match tag with
    | some i => B.env.index ++ [(i, index)]
    | none => B.env.index
  let env := if !ok then B.env else { B.env with known := progress.known, totals, guarded, index := indices }
  ({ B with items := B.items ++ [(law, proof)], tags := B.tags ++ [tag], env, progress }, ok)

def refused : Proof := .close (.refl (.bool false))

-- the builder's own bounds are counts, so a verdict is the same on every machine. this deadline is
-- the net under them, never reached by a search that keeps to them: past it the law gets no
-- certificate. the steps go back to the caller either way, so an abandoned search is refused every
-- step after and spends none of the next law's. none when the deadline came first
def withDeadline {α : Type} (ms : UInt32) (search : Unit → α) : IO (Option α) := do
  let epoch ← stepEpoch
  let work ← IO.asTask (prio := .dedicated) (do claimSteps epoch; IO.lazyPure (some ∘ search))
  let timer ← IO.asTask (prio := .dedicated) (do IO.sleep ms; return none)
  let ended ← IO.waitAny [work, timer]
  reclaimSteps
  match ended with
  | .ok found => return found
  | .error _ => return none

def k_search_ms : UInt32 := 120000

def k_totality_ms : UInt32 := 120000

def k_explain_ms : UInt32 := 10000

-- normalizing steps per search: the bound a verdict depends on. the stdlib's and the corpus's laws
-- use under 50 000
def k_norm_steps : Nat := 4000000

-- evaluation steps for a counterexample or a witness
def k_eval_fuel : Nat := 1000000

-- the `n`th lemma line, about `fn`, used by later items once the checker takes it: the certificate a
-- past run kept when it still checks, else the one `search` finds. with `--certificates`, `lemma N
-- PROOF` says which was taken, for echoc to keep
def lemma (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (law : Law) (fn n : Nat)
    (searches : List (Scope → Option Proof)) : IO Built := do
  let kept := (extra.lemmas.lookup n).bind fun e => (proofIn e).toOption
  let (tried, ok) := match kept with
    | some proof => B.push axioms law proof none none (some fn)
    | none => (B, false)
  if ok then
    if withCertificates then IO.println s!"lemma {n} {(proofOut kept.get!).shared.render}"
    return tried
  -- the bounds are counts, so a search this checker ran out of before runs out again
  if extra.unproven.contains n then return B
  let env := B.env
  let mut exhausted := true
  -- each search with steps of its own, the first that finds one taken
  for search in searches do
    resetSteps k_norm_steps
    match ← withDeadline k_totality_ms (fun _ => search env) with
    | some (some proof) =>
      let (next, ok) := B.push axioms law proof none none (some fn)
      if ok && withCertificates then IO.println s!"lemma {n} {(proofOut proof).shared.render}"
      return next
    | some none => pure ()
    | none => exhausted := false
  if exhausted && withCertificates then IO.println s!"lemma {n} unproven"
  return B

-- a branch's end that was not shown: the first of the law's definedness conditions not shown there
-- either, each searched for afresh, else the goal itself
def explainStop (extra : Extra) (i : Nat) (st : Stop) : IO Stop := do
  let some leaf := st.leaf | return st
  let conds := match extra.explains.lookup i with
    | some (.list cs) => cs
    | _ => []
  let K := kitOf leaf.E leaf.s
  for (c, j) in conds.zipIdx do
    match leaf.R.term K c with
    | some t =>
      resetSteps (k_norm_steps / 8)
      let s := { leaf.s with goal := Atom.truth t }
      match ← withDeadline k_explain_ms (fun _ => solve leaf.E leaf.locals s leaf.E.depth) with
      | some (some _) => pure ()
      | _ => return { st with what := "defined", index := j }
    | none => pure ()
  return st

def check (p : Problem) (extra : Extra) (withCertificates : Bool) : IO Unit := do
  let axioms := p.axioms.map (·.law)
  let E : Scope :=
    { P := p.program
      known := axioms.map Law.sequent
      index := (List.range axioms.length).map fun i => (i, i)
      seqs := extra.sequences.filterMap fun sh => sh.mismatch.map fun mm => (sh.d, mm, sh.w)
      loops := extra.invariants.map (·.1) }
  let mut B : Built := { env := E, progress := Progress.start p.program axioms }
  -- what the sequence theory says about each sequence, checked against its functions and never searched for
  for sh in extra.sequences do
    for k in List.range SeqShape.factCount do
      if let some law := sh.fact k then
        B := (B.push axioms law (.theory k sh) none none (sh.guards k)).1
  -- the theory says where an element read or write, the order and a mismatch have a value: none is total
  let partialByTheory := extra.sequences.flatMap fun sh => [sh.get, sh.set, sh.less, sh.mismatch].filterMap id
  -- a recursive function is total by induction, which later laws may use
  for (F, fn) in p.program.functions.zipIdx do
    match F.body with
    | some body =>
      -- a function echoc gave a domain is partial by design, and searching for its totality only fails.
      -- a loop's function has a lemma of its own, which says where it is total
      if body.calls fn && !extra.domains.any (·.1 == fn) && !extra.invariants.any (·.1 == fn) &&
          !partialByTheory.contains fn then
        let env := B.env
        resetSteps k_norm_steps
        if let some (some proof) ← withDeadline k_totality_ms (fun _ => totalityProof env F fn) then
          B := (B.push axioms (totality F fn) proof none (some fn)).1
    | none => pure ()
  -- each lemma line by its position, counted over every kind in the order they are proven
  let mut n := 0
  -- a partial function is defined where echoc says it is, once the checker agrees
  for (fn, premises) in extra.domains do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term) with
    | some F, .ok premises =>
      let law := { totality F fn with premises }
      B ← lemma B axioms extra withCertificates law fn n [fun env => solve env [] law.sequent env.depth]
    | _, _ => pure ()
    n := n + 1
  -- a loop holds what its invariants say wherever they hold where it starts, once the checker agrees
  for (fn, premises, claim, measures) in extra.invariants do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term), term claim,
        (list measures >>= fun ms => ms.mapM term) with
    | some F, .ok premises, .ok claim, .ok measures =>
      let law : Law := { params := F.params, premises, claim }
      B ← lemma B axioms extra withCertificates law fn n [fun env => loopProof env law fn measures]
    | _, _, _, _ => pure ()
    n := n + 1
  -- where the search of each law it did not prove stopped
  let mut stops : List (Nat × Stop) := []
  for (L, i) in p.laws.zipIdx do
    let offered := (extra.certificates.lookup i).bind fun e => (proofIn e).toOption
    let cached := (extra.cached.lookup i).bind fun e => (proofIn e).toOption
    -- a law echoc asks to refute has nothing to search for
    let refuting := extra.refutations.any (·.1 == i)
    let tag := some (axioms.length + i)
    match offered with
    | some proof =>
      let env := B.env
      let (next, ok) := B.push axioms L.law proof tag none
      B := next
      -- why a certificate from outside was refused, for whoever wrote it
      if !ok then IO.println s!"{i} why {explainLaw env.P env.known L.law proof}"
    | none =>
      -- a cached certificate saves the search only when it still checks
      let (tried, ok) := match cached with
        | some proof => B.push axioms L.law proof tag none
        | none => (B, false)
      if ok then B := tried
      else
        -- a cached certificate that failed stays an item, so the verdicts stay `checkEach`'s
        B := tried
        let env := B.env
        let mut proof := refused
        if !refuting then
          resetSteps k_norm_steps
          match ← withDeadline k_search_ms (fun _ => certify env L.law L.hint) with
          | some (.ok found) => proof := found
          | some (.error st) => stops := stops ++ [(i, st)]
          | none => pure ()
        B := (B.push axioms L.law proof tag none).1
  -- the verdicts, from the checker alone: `Progress.steps_eq` makes them `checkEach p.program axioms B.items`.
  -- a law tried twice is answered by its last item
  let verdicts := B.progress.verdicts
  let mut last : List (Nat × (Bool × Proof)) := []
  for ((tag, ok), (_, proof)) in (B.tags.zip verdicts).zip B.items do
    if let some k := tag then
      last := (last.filter (·.1 != k - axioms.length)) ++ [(k - axioms.length, (ok, proof))]
  for (i, (ok, proof)) in last do
    if ok then
      IO.println (if withCertificates then s!"{i} proven {(proofOut proof).shared.render}" else s!"{i} proven")
    else IO.println s!"{i} unproven"
  -- assignments, each judged by the evaluator alone
  let tried (pairs : List (Nat × SExp)) (judge : Law → List Value → Bool) (word : String) : IO Unit := do
    for (i, vals) in pairs do
      match p.laws[i]?, (list vals >>= fun vs => vs.mapM valueIn) with
      | some L, .ok vs => if judge L.law vs then IO.println s!"{i} {word}"
      | _, _ => pure ()
  tried extra.refutations (refutes p.program k_eval_fuel) "refuted"
  tried extra.witnesses (witnesses p.program k_eval_fuel) "witnessed"
  -- where a search stopped, for echoc to say. never a verdict: a law is unproven by its line alone
  for (i, st) in stops do
    if last.any (fun (j, (ok, _)) => j == i && !ok) then
      let st ← explainStop extra i st
      IO.println s!"{i} stopped ({" ".intercalate (st.path.map toString)}) {st.what} {st.index}"
  -- premises that never all hold, once the checker takes a proof of `false` from them
  for i in extra.vacuous do
    if let some L := p.laws[i]? then
      let law := { L.law with claim := .bool false }
      let env := B.env
      resetSteps k_norm_steps
      if let some (.ok proof) ← withDeadline k_search_ms (fun _ => certify env law (.atom "done")) then
        let (next, ok) := B.push axioms law proof none none
        B := next
        if ok then IO.println s!"{i} vacuous"

def evaluate (p : Problem) (extra : Extra) : IO Unit := do
  for e in extra.evals do
    match term e with
    | .ok t =>
      match evalTerm p.program 100000 emptyEnv [] t with
      | some v => IO.println (valueOut v)
      | none => IO.println "undefined"
    | .error msg => IO.println s!"error {msg}"

def main (args : List String) : IO UInt32 := do
  let text ← (← IO.getStdin).readToEnd
  match problem (statementOnly text) with
  | .error msg =>
    IO.println s!"error {msg}"
    return 2
  | .ok p =>
    match args with
    | "check" :: rest =>
      check p (extras text) (rest.contains "--certificates")
      -- a search past its deadline is still running, and returning from main would wait for it
      (← IO.getStdout).flush
      IO.Process.exit 0
    | ["eval"] => evaluate p (extras text); return 0
    | _ =>
      IO.eprintln "usage: echo-checker check [--certificates] | eval"
      return 2
