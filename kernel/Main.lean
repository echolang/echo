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
          invariants and where it ends. checked like any law, then used at every call. a
          `(cached-lemma FN PROOF)` line offers either lemma about FN a certificate, used when it checks;
          with `--certificates`, `lemma FN PROOF` names the one each took
  eval    one line per `(eval TERM)` entry: the value Core gives the closed term, or `undefined`

every `proven` comes from `checkEach`, whose soundness theorem is `checkEach_sound`, every `refuted`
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

def extraKinds : List String :=
  ["certificate", "cached", "eval", "refute", "witness", "domain", "invariant", "cached-lemma"]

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
    | .ok [.list [.atom "cached-lemma", fn, proof]] =>
      match nat fn with
      | .ok fn => { x with lemmas := x.lemmas ++ [(fn, proof)] }
      | .error _ => x
    | .ok [.list [.atom "eval", t]] => { x with evals := x.evals ++ [t] }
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
-- certificate, and the abandoned search runs on until the process exits
def withDeadline (ms : UInt32) (search : Unit → Option Proof) : IO (Option Proof) := do
  let work ← IO.asTask (prio := .dedicated) (IO.lazyPure search)
  let timer ← IO.asTask (prio := .dedicated) (do IO.sleep ms; return none)
  match ← IO.waitAny [work, timer] with
  | .ok found => return found
  | .error _ => return none

def k_search_ms : UInt32 := 120000

def k_totality_ms : UInt32 := 120000

-- normalizing steps per search: the bound a verdict depends on. the stdlib's and the corpus's laws
-- use under 50 000
def k_norm_steps : Nat := 4000000

-- evaluation steps for a counterexample or a witness
def k_eval_fuel : Nat := 1000000

-- a lemma about `fn`, used by later items once the checker takes it: the certificate a past run kept
-- when it still checks, else the one `search` finds. with `--certificates`, `lemma FN PROOF` says
-- which was taken, for echoc to keep
def lemma (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (law : Law) (fn : Nat)
    (search : Scope → Option Proof) : IO Built := do
  let kept := (extra.lemmas.lookup fn).bind fun e => (proofIn e).toOption
  let (tried, ok) := match kept with
    | some proof => B.push axioms law proof none none (some fn)
    | none => (B, false)
  if ok then
    if withCertificates then IO.println s!"lemma {fn} {(proofOut kept.get!).render}"
    return tried
  let env := B.env
  resetSteps k_norm_steps
  match ← withDeadline k_totality_ms (fun _ => search env) with
  | some proof =>
    let (next, ok) := B.push axioms law proof none none (some fn)
    if ok && withCertificates then IO.println s!"lemma {fn} {(proofOut proof).render}"
    return next
  | none => return B

def check (p : Problem) (extra : Extra) (withCertificates : Bool) : IO Unit := do
  let axioms := p.axioms.map (·.law)
  let E : Scope :=
    { P := p.program
      known := axioms.map Law.sequent
      index := (List.range axioms.length).map fun i => (i, i) }
  let mut B : Built := { env := E, progress := Progress.start p.program axioms }
  -- a recursive function is total by induction, which later laws may use
  for (F, fn) in p.program.functions.zipIdx do
    match F.body with
    | some body =>
      -- a function echoc gave a domain is partial by design, and searching for its totality only fails.
      -- a loop's function has a lemma of its own, which says where it is total
      if body.calls fn && !extra.domains.any (·.1 == fn) && !extra.invariants.any (·.1 == fn) then
        let env := B.env
        resetSteps k_norm_steps
        if let some proof ← withDeadline k_totality_ms (fun _ => totalityProof env F fn) then
          B := (B.push axioms (totality F fn) proof none (some fn)).1
    | none => pure ()
  -- a partial function is defined where echoc says it is, once the checker agrees
  for (fn, premises) in extra.domains do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term) with
    | some F, .ok premises =>
      let law := { totality F fn with premises }
      B ← lemma B axioms extra withCertificates law fn (fun env => solve env [] law.sequent env.depth)
    | _, _ => pure ()
  -- a loop holds what its invariants say wherever they hold where it starts, once the checker agrees
  for (fn, premises, claim, measures) in extra.invariants do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term), term claim,
        (list measures >>= fun ms => ms.mapM term) with
    | some F, .ok premises, .ok claim, .ok measures =>
      let law : Law := { params := F.params, premises, claim }
      B ← lemma B axioms extra withCertificates law fn (fun env => loopProof env law fn measures)
    | _, _, _, _ => pure ()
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
        let proof ← if refuting then pure refused else do
          resetSteps k_norm_steps
          let found ← withDeadline k_search_ms (fun _ => certify env L.law L.hint)
          pure (found.getD refused)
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
      IO.println (if withCertificates then s!"{i} proven {(proofOut proof).render}" else s!"{i} proven")
    else IO.println s!"{i} unproven"
  -- assignments, each judged by the evaluator alone
  let tried (pairs : List (Nat × SExp)) (judge : Law → List Value → Bool) (word : String) : IO Unit := do
    for (i, vals) in pairs do
      match p.laws[i]?, (list vals >>= fun vs => vs.mapM valueIn) with
      | some L, .ok vs => if judge L.law vs then IO.println s!"{i} {word}"
      | _, _ => pure ()
  tried extra.refutations (refutes p.program k_eval_fuel) "refuted"
  tried extra.witnesses (witnesses p.program k_eval_fuel) "witnessed"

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
