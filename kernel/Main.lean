import EchoKernel
import EchoKernel.Builder.Search
import EchoKernel.Builder.Cert
import EchoKernel.Builder.Explain
import EchoKernel.Builder.Share
import EchoKernel.Builder.Instance
import EchoKernel.Builder.Portable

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
          invariants and where it ends. checked like any law, then used at every call. where that
          lemma is not proven, each `(stage FN (PREMISE...) CLAIM)` line after it asks for one round
          of the loop: CLAIM says its next round starts with one invariant holding, and the stages of
          FN before it are known to its search; then `(invariant FN (PREMISE...) CLAIM (MEASURE...)
          staged)` asks for the lemma again with every stage proven known. N counts the lemma lines
          in the order domains, then invariants and stages as listed, and each is proven in that order before the
          first law, except one a `(lemma-at N LINE (C...))` line places just before law line LINE,
          with the contracts proven by then outside components C: a `(cached-lemma N PROOF)` line offers the
          Nth a certificate, used when it checks; with `--certificates`, `lemma N PROOF` names the
          one each took, and `lemma N unproven HASH` one whose search ended without one, HASH what it
          searched with: an `(unproven-lemma N HASH)` line, echoc's record of that answer from this
          checker, skips the search on the same, and `(unproven-lemma N)` whatever it would search with. a `(sequence SHAPE)` line names a sequence's datatype and the functions
          echoc minted over it: every fact of the sequence theory about them is taken without a search,
          checked as `Proof.theory`. where the search of a law ends without a certificate,
          `<index> stopped (PATH) WHAT N` names the step of its hint it stopped at, by the continuation
          taken at each step before it, and what was not shown there, `spent` where the law's steps
          ran out first, and after a `goal` stop
          `<index> known ATOM` per fact the branch held and `<index> goal ATOM`: an `(explain INDEX (COND...))`
          line gives the conditions that keep the law defined, and at the end of a branch the first
          not shown is `defined N`. a `(vacuous INDEX)` line adds `<index> vacuous` once the checker
          takes a proof that the law's premises never all hold. each law's lines are written, and
          flushed, as soon as it is settled, and `trying law I`, `trying lemma N`, `trying totality FN`
          and `trying vacuous I` before each search, so a run that stops partway says what it was
          doing: a `(skip I)` line answers law I `unproven` without a search, and `(skip-totality FN)`
          searches for no proof that FN is total. a certificate the builder made that the checker
          refuses is `<index> why REASON` as well. a `(contract I FN C)` line makes law I, once
          proven, read at every call of FN by each later law not blind to component C, which a
          `(component I (C...))` line lists, and `(contract I FN C open)` the same without keeping a
          call of FN as it stands; a `(handed I (PREMISE...) (HANDED...) (FITTING...))` line says,
          over FN's parameters, what a law's argument is handed with and what FN's answer then holds:
          `trying fits FN` before, and `fits I PROOF` after, the lemma that it is handed so (of an
          open contract's FN), else that it fits wherever its arguments are handed, else where that
          contract holds, which `(cached-fits I PROOF)` offers and `(skip-fits FN)` skips. a `(bounded I
          (PREMISE...) (HANDED...))` line, over law I's own parameters, asks once it is proven for the
          lemma that its function's answer is handed so where the bound it puts on the answer's length
          lies below half: `bounded I PROOF` after, which `(cached-bounded I PROOF)` offers. `<index> exhausted HASH` follows the stop of a search that
          ran to the end of its counts, HASH what it searched with; on `(exhausted I HASH)` with the same
          the search is not made, and `<index> recalled` asks echoc to say what it said then. a search
          for a fact no line asks for (that a function is total, that an answer fits) is answered
          `aside HASH PROOF`, or `aside HASH` where it ended without one, and offered back by the same
          line: the proof is used when it checks, and a search that found nothing is not made again.
          a `(store DIR)` line
          names a directory of proofs by a hash of what they state, their numbers written as what they
          name (`Portable`): read before a search, written after a long one, checked like any other.
          with `--stats`, each search writes `stats WHAT steps N nodes N kits N learned N per-node N` to
          stderr: the steps it spent, the sequents it visited, the kits it learned afresh and the
          hypotheses they learned. read by nothing, a verdict least of all. each `(instance ...)` line
          is stepped just after the law line it reads, once its map is completed and what it owes at
          the type searched for (`trying totality FN`, `trying instance N`), and answered
          `instance N proven` or `instance N unproven`; `(instance-contract N FN C)` makes a taken one
          a contract of FN outside component C, and `(skip-instance N)` answers it without a search
  eval    one line per `(eval TERM)` entry: the value Core gives the closed term, or `undefined`

a statement that does not read, or whose program is one no law is checked of (`Program.checkable`), is answered
`error REASON` and exit 2.

every `proven` and `vacuous` comes from `checkEach`, whose soundness theorem is `checkEach_sound`, every `refuted`
from `refutes` (`refutes_sound`) and every `witnessed` from `witnesses` (`witnesses_sound`). the statement
is what `Wire.problem` read, never something the builder or a certificate wrote
-/

open EchoKernel EchoKernel.Builder EchoKernel.Wire

-- the certificates offered from outside, the closed terms to evaluate and the assignments to try
structure Extra where
  -- a certificate is kept as its text, read only where it is tried
  certificates : Std.HashMap Nat String := {}
  cached : Std.HashMap Nat String := {}
  evals : List SExp := []
  refutations : List (Nat × SExp) := []
  witnesses : List (Nat × SExp) := []
  domains : List (Nat × SExp) := []
  -- a loop's lemma with its measures and whether it reads the stages, or one of its stages with none
  invariants : List (Nat × SExp × SExp × Option (SExp × Bool)) := []
  lemmas : Std.HashMap Nat String := {}
  -- a lemma line echoc recorded unproven, by what it searched with; none for one a run of this
  -- invocation stopped in, not searched again whatever it would search with
  unproven : List (Nat × Option Nat) := []
  sequences : List SeqShape := []
  explains : List (Nat × SExp) := []
  vacuous : List Nat := []
  skipped : List Nat := []
  skippedTotality : List Nat := []
  -- a law line that, once proven, is read at the calls of a function, and the component it is in
  contracts : List (Nat × Nat × Nat) := []
  -- a contract line read at a call without keeping the call as it stands: a type's invariant, which
  -- what the function's body says gives as well
  openContracts : List Nat := []
  -- the components whose contracts a law line does not read: its own target's, so no two laws about
  -- functions that call each other lean on each other
  components : List (Nat × List Nat) := []
  -- a function the search for what it answers fitting stopped a run in, not searched again
  skippedFits : List Nat := []
  -- a law line whose search ran to the end of its counts in a run before, by what it searched with
  exhausted : List (Nat × Nat) := []
  -- a lemma line proven just before a law line, blind to the contracts of some components: a loop's
  -- lemma reads the contracts of the functions it calls, once they are proven
  lemmaSlots : List (Nat × Nat × List Nat) := []
  -- the certificate a run before took that what a contract law line's function answers fits
  cachedFits : Std.HashMap Nat String := {}
  -- what the answer of a contract law line's function is handed with, over its own parameters: the
  -- premises, then all a law's argument is handed with, then that every sequence in it fits
  handed : List (Nat × List Term × List Term × List Term) := []
  -- of a contract law line bounding its function's answer's length, over the law's own parameters: its
  -- premises and the bound below half the address space, then all the answer is then handed with
  bounded : List (Nat × List Term × List Term) := []
  -- the certificate a run before took for that
  cachedBounded : Std.HashMap Nat String := {}
  -- an instance line that, once taken, is read at the calls of a function, and the component it is in
  instanceContracts : List (Nat × Nat × Nat) := []
  -- an instance line a run before stopped in, answered without a search
  skippedInstances : List Nat := []
  -- a lemma line proven before under a law line's assumptions, by both lines
  scopedLemmas : Std.HashMap (Nat × Nat) String := {}
  -- a lemma line searched under a law line's assumptions in vain, by both lines and what it searched with
  unprovenScoped : List (Nat × Nat × Option Nat) := []
  -- what a run before found of a search for a fact of its own, by what it searched with: a certificate, or none
  asides : Std.HashMap Nat (Option String) := {}
  -- the directory certificates are kept in by what they are of, for any program's run
  store : Option String := none

def extraKinds : List String :=
  ["certificate", "cached", "eval", "refute", "witness", "domain", "invariant", "stage", "cached-lemma", "unproven-lemma", "sequence",
    "explain", "vacuous", "skip", "skip-totality", "contract", "component", "skip-fits", "exhausted", "cached-fits",
    "lemma-at", "handed", "bounded", "cached-bounded", "instance-contract", "skip-instance", "cached-scoped-lemma",
    "unproven-scoped-lemma", "aside", "store"]

-- a line's entries, a shared one expanded as the statement's reader expands it
def readExpanded (line : String) : Except String (List SExp) := do (← scan line).mapM expand

-- a line's kind, the `n` numbers after it and the text past them, unread
def offeredLine (line : String) (n : Nat) : Option (List Nat × String) := do
  let inner := ((line.dropEnd 1).drop 1).copy
  let (words, rest) ← (List.range (n + 1)).foldlM (fun ((words : List String), (rest : String)) _ => do
    let end_ := rest.find ' '
    let word := (rest.extract rest.startPos end_)
    some (words ++ [word], (rest.extract end_ rest.endPos).drop 1 |>.copy)) ([], inner)
  let ns ← (words.drop 1).mapM String.toNat?
  some (ns, rest)

-- a line that offers a certificate: megabytes, kept as they came until something tries it
def offering (x : Extra) (line : String) : Option Extra := do
  let offers := fun (kind : String) => line.startsWith s!"({kind} "
  let one := fun (add : Nat → String → Extra) => do
    let ([i], text) ← offeredLine line 1 | none
    some (add i text)
  if offers "cached" then one fun i text => { x with cached := x.cached.insertIfNew i text }
  else if offers "certificate" then one fun i text => { x with certificates := x.certificates.insertIfNew i text }
  else if offers "cached-lemma" then one fun i text => { x with lemmas := x.lemmas.insertIfNew i text }
  else if offers "cached-fits" then one fun i text => { x with cachedFits := x.cachedFits.insertIfNew i text }
  else if offers "cached-bounded" then one fun i text => { x with cachedBounded := x.cachedBounded.insertIfNew i text }
  else if offers "aside" then one fun i text => { x with asides := x.asides.insertIfNew i (if text.isEmpty then none else some text) }
  else if offers "cached-scoped-lemma" then do
    let ([n, i], text) ← offeredLine line 2 | none
    some { x with scopedLemmas := x.scopedLemmas.insertIfNew (n, i) text }
  else none

def extras (text : String) : Extra :=
  (text.splitOn "\n").foldl (fun x line => if let some x := offering x line then x else
    match readExpanded line with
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
      | .ok fn => { x with invariants := x.invariants ++ [(fn, premises, claim, some (measures, false))] }
      | .error _ => x
    | .ok [.list [.atom "invariant", fn, premises, claim, measures, .atom "staged"]] =>
      match nat fn with
      | .ok fn => { x with invariants := x.invariants ++ [(fn, premises, claim, some (measures, true))] }
      | .error _ => x
    | .ok [.list [.atom "stage", fn, premises, claim]] =>
      match nat fn with
      | .ok fn => { x with invariants := x.invariants ++ [(fn, premises, claim, none)] }
      | .error _ => x
    | .ok [.list [.atom "unproven-lemma", n]] =>
      match nat n with
      | .ok n => { x with unproven := x.unproven ++ [(n, none)] }
      | .error _ => x
    | .ok [.list [.atom "unproven-lemma", n, fp]] =>
      match nat n, nat fp with
      | .ok n, .ok fp => { x with unproven := x.unproven ++ [(n, some fp)] }
      | _, _ => x
    | .ok [.list [.atom "lemma-at", n, line, cs]] =>
      match nat n, nat line, (list cs >>= fun cs => cs.mapM nat) with
      | .ok n, .ok line, .ok cs => { x with lemmaSlots := x.lemmaSlots ++ [(n, line, cs)] }
      | _, _, _ => x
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
    | .ok [.list [.atom "skip", i]] =>
      match nat i with
      | .ok i => { x with skipped := x.skipped ++ [i] }
      | .error _ => x
    | .ok [.list [.atom "skip-totality", fn]] =>
      match nat fn with
      | .ok fn => { x with skippedTotality := x.skippedTotality ++ [fn] }
      | .error _ => x
    | .ok [.list [.atom "store", .str dir]] => { x with store := some dir }
    | .ok [.list [.atom "exhausted", i, fp]] =>
      match nat i, nat fp with
      | .ok i, .ok fp => { x with exhausted := x.exhausted ++ [(i, fp)] }
      | _, _ => x
    | .ok [.list [.atom "skip-fits", fn]] =>
      match nat fn with
      | .ok fn => { x with skippedFits := x.skippedFits ++ [fn] }
      | .error _ => x
    | .ok [.list [.atom "contract", i, fn, c]] =>
      match nat i, nat fn, nat c with
      | .ok i, .ok fn, .ok c => { x with contracts := x.contracts ++ [(i, fn, c)] }
      | _, _, _ => x
    | .ok [.list [.atom "contract", i, fn, c, .atom "open"]] =>
      match nat i, nat fn, nat c with
      | .ok i, .ok fn, .ok c => { x with contracts := x.contracts ++ [(i, fn, c)], openContracts := x.openContracts ++ [i] }
      | _, _, _ => x
    | .ok [.list [.atom "handed", i, ps, hs, fs]] =>
      let terms := fun (e : SExp) => list e >>= fun ts => ts.mapM term
      match nat i, terms ps, terms hs, terms fs with
      | .ok i, .ok ps, .ok hs, .ok fs => { x with handed := x.handed ++ [(i, ps, hs, fs)] }
      | _, _, _, _ => x
    | .ok [.list [.atom "bounded", i, ps, hs]] =>
      let terms := fun (e : SExp) => list e >>= fun ts => ts.mapM term
      match nat i, terms ps, terms hs with
      | .ok i, .ok ps, .ok hs => { x with bounded := x.bounded ++ [(i, ps, hs)] }
      | _, _, _ => x
    | .ok [.list [.atom "instance-contract", n, fn, c]] =>
      match nat n, nat fn, nat c with
      | .ok n, .ok fn, .ok c => { x with instanceContracts := x.instanceContracts ++ [(n, fn, c)] }
      | _, _, _ => x
    | .ok [.list [.atom "skip-instance", n]] =>
      match nat n with
      | .ok n => { x with skippedInstances := x.skippedInstances ++ [n] }
      | .error _ => x
    | .ok [.list [.atom "unproven-scoped-lemma", n, i, fp]] =>
      match nat n, nat i, nat fp with
      | .ok n, .ok i, .ok fp => { x with unprovenScoped := x.unprovenScoped ++ [(n, i, some fp)] }
      | _, _, _ => x
    | .ok [.list [.atom "unproven-scoped-lemma", n, i]] =>
      match nat n, nat i with
      | .ok n, .ok i => { x with unprovenScoped := x.unprovenScoped ++ [(n, i, none)] }
      | _, _ => x
    | .ok [.list [.atom "component", i, cs]] =>
      match nat i, (list cs >>= fun cs => cs.mapM nat) with
      | .ok i, .ok cs => { x with components := x.components ++ [(i, cs)] }
      | _, _ => x
    | _ => x) {}

-- the statement without the lines only `extras` reads
def statementOnly (text : String) : String :=
  "\n".intercalate ((text.splitOn "\n").filter fun line =>
    !extraKinds.any (fun kind => line.startsWith s!"({kind} ") && match readExpanded line with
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

-- one line, flushed: a reader waiting on a run that stops partway has every line written before it
def say (line : String) : IO Unit := do
  let out ← IO.getStdout
  out.putStrLn line
  out.flush

-- a fact known under assumptions, and how a law making them reads it
structure Under where
  -- the function it is read at the calls of: a loop's or a domain's lemma, or a contract
  fn : Option Nat := none
  stage : Bool := false
  -- the sequent a contract is read as at a call, and its component
  contract : Option (Sequent × Nat) := none
  -- a contract read without keeping the call as it stands
  opened : Bool := false
  -- the problem's index of the law it is, which a proof may apply
  tag : Option Nat := none

-- normalizing steps per search: the bound a verdict depends on. the stdlib's and the corpus's laws
-- use under 50 000
def k_norm_steps : Nat := 4000000

-- a first go at each of several searches: most that find one find it here, and one that cannot is left early
def k_first_steps : Nat := 500000

-- the steps each of a lemma's searches is given in turn, up to `limit`: one that can find it mostly needs
-- little, and which of them can is not known, so all of them have little before any has much. those of
-- the first go where the lemma is placed, the others only once a law needs it
def goes (limit : Nat) : List Nat × List Nat :=
  ([k_norm_steps / 16], [k_norm_steps * 3 / 8].filter (· < limit) ++ [limit])

-- a lemma line: its position, the function it is about, the lemma and how to search for it
structure LemmaJob where
  n : Nat
  fn : Nat
  law : Law
  search : Scope → Option Proof
  stage : Bool := false
  -- the loop's lemma line whose being proven makes this one unneeded: a stage, or the lemma again
  -- with the stages known
  rescues : Option Nat := none
  -- the steps its search may take: a few for a loop's lemma its stages and the lemma again may rescue
  limit : Nat := k_norm_steps

-- a lemma line not proven at its place by the few steps given it there, left until a law that reaches it
-- needs more than a few of its own
structure Deferred where
  job : LemmaJob
  -- the components whose contracts its search does not read
  blind : Option (List Nat)
  -- what its search read at its place, as a hash
  print : Nat

structure Built where
  env : Scope
  deferred : List Deferred := []
  -- the same of a lemma line under a law's assumptions: the line, the law line, and what its search read
  scopedDeferred : List (Nat × Nat × Nat) := []
  -- the lemma lines proven so far, by position
  lemmaLines : List Nat := []
  -- the checker's verdict on each item so far, and what later items may use
  progress : Progress
  -- each proven law that is a contract: the function, its index among what is known, the sequent it
  -- is read as at a call, and its component
  contracts : List (Nat × Nat × Sequent × Nat) := []
  -- the indices among what is known of the open ones, read at a call whose function is not held
  opened : List Nat := []
  -- what has been taken so far, as a hash: with a law and its hint, all a search for it reads
  taken : UInt64 := 7
  -- what of that is lemma lines, and what each states: when one is taken moves with what a run was offered
  takenOfLemmas : UInt64 := 0
  lemmas : List UInt64 := []
  -- the functions whose answer is shown to fit wherever their arguments do, and those it was not, each
  -- under the assumptions it was searched with
  fitting : List (Nat × List Assumption) := []
  unfitting : List (Nat × List Assumption) := []
  -- the functions whose answer is shown handed as a law's argument is, and those it was not
  handing : List (Nat × List Assumption) := []
  unhanded : List (Nat × List Assumption) := []
  -- the contract law lines a lemma that their function's answer fits was taken for
  fitted : List Nat := []
  -- what each fact known under assumptions is, by its place among them
  underUse : List Under := []
  -- the lemma lines proven under assumptions, with them
  scopedLines : List (Nat × List Assumption) := []
  -- what the program's functions and datatypes are, and what each fact known states, for a certificate to name
  naming : Naming := {}
  axioms : List Law := []

-- checks one item and adds it to what later items may use when the checker takes it
-- `guard` names a function the law says is defined wherever its premises hold
def atomHash : Atom → UInt64
  | .defined t => mixHash 1 t.digest
  | .same t u => mixHash 2 (mixHash t.digest u.digest)

def sequentHash (s : Sequent) : UInt64 :=
  let vars := s.vars.foldl (fun h (i, ty) => mixHash h (mixHash (hash i) ty.digest)) 17
  s.atoms.foldl (fun h a => mixHash h (atomHash a)) vars

def Built.push (B : Built) (axioms : List Law) (law : Law) (proof : Proof) (tag : Option Nat) (total : Option Nat)
    (guard : Option Nat := none) : Built × Bool :=
  let progress := B.progress.step B.env.P law proof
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
  let joined := law.joins ok
  let env := if !joined then B.env else { B.env with known := progress.known, totals, guarded, index := indices }
  let underUse := if law.scopes ok then B.underUse ++ [{ fn := guard, tag }] else B.underUse
  let naming := if joined then { B.naming with known := B.naming.known.push (B.naming.names.sequent law.sequent) } else B.naming
  let taken := if !ok then B.taken else
    B.taken + mixHash (sequentHash law.sequent) (mixHash (hash total) (mixHash (hash guard) (hash tag)))
  ({ B with env, progress, taken, underUse, naming }, ok)

-- what a certificate of an item searched for with `E` names things by
def Built.namingFor (B : Built) (E : Scope) : Naming :=
  let own := B.naming.known
  { B.naming with known := own ++ ((E.known.drop own.size).map B.naming.names.sequent).toArray }

-- whether the checker takes `proof` of `law` here, as a push would find
def Built.taking (B : Built) (law : Law) (proof : Proof) : Bool :=
  (B.progress.step B.env.P law proof).verdicts.getLast? == some true

def Built.write (B : Built) (E : Scope) (law : Law) (proof : Proof) : String :=
  (B.namingFor E).write (B.naming.claim law) proof

def Built.read (B : Built) (E : Scope) (text : String) : Option Proof :=
  shareProof <$> (B.namingFor E).read text

-- a search shorter than this is made again rather than its certificate kept for other programs
def k_worth_keeping_ms : Nat := 5

initialize storeAt : IO.Ref (Option String) ← IO.mkRef none

-- the certificate a run of any program kept of what `law` states. it is checked like any other
def Built.stored (B : Built) (E : Scope) (law : Law) : IO (Option (Proof × String)) := do
  let some dir ← storeAt.get | return none
  try
    let text ← IO.FS.readFile s!"{dir}/{B.naming.claim law}.proof"
    return (B.read E text).map (·, text)
  catch _ => return none

-- written beside its place and moved there, so a reader never meets half of one
def Built.store (B : Built) (law : Law) (text : String) (ms : Nat) : IO Unit := do
  let some dir ← storeAt.get | return
  if ms < k_worth_keeping_ms then return
  try
    let path := s!"{dir}/{B.naming.claim law}.proof"
    let staged := s!"{path}.{← IO.Process.getPID}"
    IO.FS.writeFile staged text
    IO.FS.rename staged path
  catch _ => return

def refused : Proof := .close (.refl (.bool false))

-- how often a deadline's timer looks whether its search ended
def k_look_up_ms : UInt32 := 100

-- the builder's own bounds are counts, so a verdict is the same on every machine. this deadline is
-- the net under them, never reached by a search that keeps to them: past it the law gets no
-- certificate. the steps go back to the caller either way, so an abandoned search is refused every
-- step after, breaks off at its next one, stops the solver call it is in, and spends none of the next
-- law's. none when the deadline came first
def withDeadline {α : Type} (ms : UInt32) (search : Unit → α) : IO (Option α) := do
  let epoch ← stepEpoch
  let work ← IO.asTask (prio := .dedicated) do
    claimSteps epoch
    let found ← IO.lazyPure (some ∘ search)
    dropMemos
    return found
  -- the timer looks up now and then, so the thread of a search that ended does not sleep out its deadline
  let over ← IO.mkRef false
  let timer ← IO.asTask (prio := .dedicated) do
    for _ in List.range (ms / k_look_up_ms).toNat do
      if ← over.get then break
      IO.sleep k_look_up_ms
    return none
  let ended ← IO.waitAny [work, timer]
  over.set true
  reclaimSteps
  match ended with
  | .ok found => return found
  | .error _ => return none

def k_search_ms : UInt32 := 120000

def k_totality_ms : UInt32 := 120000

def k_explain_ms : UInt32 := 10000

-- what a law's answer fits is found with fewer or not at all, and one not found loses no law by itself
def k_aside_steps : Nat := k_norm_steps / 2

-- evaluation steps for a counterexample or a witness
def k_eval_fuel : Nat := 1000000

-- whether `--stats` asked for what each search spent, on stderr, and when the search began
initialize statsWanted : IO.Ref Bool ← IO.mkRef false
initialize searchBegan : IO.Ref Nat ← IO.mkRef 0

-- what the search just done spent, written where `--stats` asked
def sayStats (what : String) : IO Unit := do
  let (used, st) ← takeStats
  if ← statsWanted.get then
    let per := if st.nodes == 0 then 0 else used / st.nodes
    let ms := (← IO.monoMsNow) - (← searchBegan.get)
    IO.eprintln s!"stats {what} steps {used} nodes {st.nodes} kits {st.kits} learned {st.learned} per-node {per} ms {ms} solves {st.solves} refuted {st.refuted} held {st.held} solver-ms {st.solverNanos / 1000000}"

-- a fresh count, and nothing a search before this one solved but `again`, one more go at the same
def freshSearch (limit : Nat := k_norm_steps) (again : Bool := false) : IO Unit := do
  resetSteps limit
  let _ ← takeStats
  searchBegan.set (← IO.monoMsNow)
  if !again then clearSatAnswers

-- callees' laws read at their calls kept as they stand, and only a gap they leave open searched again
-- with the bodies read too; none when a deadline came first
def searchLaw (env : Scope) (law : Law) (hint : SExp) (label : String := "fits") (limit : Nat := k_norm_steps)
    (again : Bool := false) : IO (Option (Except Stop Proof)) := do
  freshSearch limit again
  let found ← withDeadline k_search_ms (fun _ => certify { env with holding := !env.contracted.isEmpty } law hint)
  sayStats label
  return found

-- what is read at calls, as a hash of what each states: a run that proves a lemma at its place and one
-- that proves it only where a law needs it read the same after it, in another order
def _root_.EchoKernel.Builder.Scope.guardedHash (E : Scope) : UInt64 :=
  E.guarded.foldl (fun h (fn, _, L) => h + mixHash (hash fn) (sequentHash L)) 0

-- what a lemma line's search reads, as a hash: on the same, one that found nothing finds nothing again
def lemmaPrint (B : Built) (env : Scope) (law : Law) : Nat :=
  (mixHash (mixHash B.taken env.guardedHash) (sequentHash law.sequent)).toNat

-- the same of a search no line asks for, whatever lemmas are known by then: its answers are kept for one
-- statement, where that is only a question of which were proven at their place and which once needed
def asidePrint (B : Built) (env : Scope) (law : Law) : Nat :=
  let guarded := env.guarded.foldl (fun h (fn, _, L) =>
    let one := mixHash (hash fn) (sequentHash L)
    if B.lemmas.contains one then h else h + one) 0
  (mixHash (mixHash (B.taken - B.takenOfLemmas) guarded) (sequentHash law.sequent)).toNat

-- the searches made so far that no line asks for: the same made again, with a lemma more known, is another
initialize asked : IO.Ref (List Nat) ← IO.mkRef []

-- a search for a fact of its own, no line's: made once, `aside HASH PROOF` or `aside HASH` saying what came
-- of it, for echoc to offer back to a run of the same statement. none is a deadline, which says nothing
def aside (extra : Extra) (withCertificates : Bool) (B : Built) (env : Scope) (law : Law) (what : String)
    (search : IO (Option (Option Proof))) : IO (Option Proof) := do
  let print := asidePrint B env law
  let fp := print + (← asked.get).count print
  asked.modify (print :: ·)
  let kept := extra.asides[fp]?
  if let some (some text) := kept then
    if let some proof := B.read env text then
      if withCertificates then say s!"aside {fp} {text}"
      return some proof
  if let some (proof, text) ← B.stored env law then
    if B.taking law proof then
      if withCertificates then say s!"aside {fp} {text}"
      return some proof
  if kept matches some none then
    if withCertificates then say s!"aside {fp}"
    return none
  say s!"trying {what}"
  let began ← IO.monoMsNow
  let some found := (← search).map (·.map shareProof) | return none
  let took := (← IO.monoMsNow) - began
  match found with
  | some proof =>
    let text := B.write env law proof
    B.store law text took
    if withCertificates then say s!"aside {fp} {text}"
  | none => if withCertificates then say s!"aside {fp}"
  return found

-- one a law's own search makes
def asideLaw (extra : Extra) (withCertificates : Bool) (B : Built) (env : Scope) (law : Law) (what : String) :
    IO (Option Proof) :=
  aside extra withCertificates B env law what do
    match ← searchLaw env law (.atom "done") what k_aside_steps with
    | some (.ok proof) => return some (some proof)
    | some (.error _) => return some none
    | none => return none

-- one bounded by the totality deadline, on steps of its own
def asideSolve (extra : Extra) (withCertificates : Bool) (B : Built) (env : Scope) (law : Law) (what : String)
    (search : Unit → Option Proof) (ms : UInt32 := k_totality_ms) : IO (Option Proof) :=
  aside extra withCertificates B env law what do
    freshSearch
    let found ← withDeadline ms search
    sayStats what
    return found

-- a lemma line just taken, `B` what was built before it
def Built.countLemma (next B : Built) (fn : Nat) (law : Law) : Built :=
  { next with
    takenOfLemmas := B.takenOfLemmas + (next.taken - B.taken)
    lemmas := mixHash (hash fn) (sequentHash law.sequent) :: B.lemmas }

-- a lemma line pushed: a loop's lemma read at its calls, a stage known to the searches of its loop
def Built.pushLemma (B : Built) (axioms : List Law) (law : Law) (proof : Proof) (fn n : Nat) (stage : Bool) : Built × Bool :=
  let index := B.progress.known.length
  let (next, ok) := B.push axioms law proof none none (if stage then none else some fn)
  let next := if ok then { next.countLemma B fn law with lemmaLines := next.lemmaLines ++ [n] } else next
  if ok && stage then ({ next with env := { next.env with stages := next.env.stages ++ [(fn, index, law.sequent)] } }, ok)
  else (next, ok)

-- the certificates kept of a lemma line, tried in turn
def Built.lemmaKept (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (env : Scope)
    (job : LemmaJob) : IO (Option Built) := do
  let offered := extra.lemmas[job.n]?.bind fun text => (B.read env text).map (·, text)
  for (proof, text) in offered.toList ++ (← B.stored env job.law).toList do
    let (next, ok) := B.pushLemma axioms job.law proof job.fn job.n job.stage
    if ok then
      if withCertificates then say s!"lemma {job.n} {text}"
      return some next
  return none

-- one of `searches` given each of `steps` in turn, the first that finds one taken
def Built.lemmaSearch (B : Built) (axioms : List Law) (withCertificates : Bool) (env : Scope) (job : LemmaJob)
    (searches : List (Scope → Option Proof)) (steps : List Nat) : IO (Option Built) := do
  say s!"trying lemma {job.n}"
  let began ← IO.monoMsNow
  let mut again := false
  for (steps, search) in steps.flatMap fun steps => searches.map (steps, ·) do
    freshSearch steps again
    again := true
    let found ← withDeadline k_totality_ms (fun _ => search env)
    sayStats s!"lemma {job.n}"
    if let some (some proof) := found then
      let proof := shareProof proof
      let (next, ok) := B.pushLemma axioms job.law proof job.fn job.n job.stage
      if ok then
        let text := B.write env job.law proof
        B.store job.law text ((← IO.monoMsNow) - began)
        if withCertificates then say s!"lemma {job.n} {text}"
        return some next
  return none

-- a branch's end that was not shown: the first of the law's definedness conditions not shown there
-- either, each searched for afresh, else the goal itself
def explainStop (extra : Extra) (i : Nat) (st : Stop) : IO Stop := do
  let some leaf := st.leaf | return st
  if st.what != "goal" then return st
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

-- the facts a stopped branch had and what it still had to show, each as its kit reads it: a fact
-- under the others, since under its own rule it is only `true`
def k_leaf_facts : Nat := 48

def sayLeaf (i : Nat) (leaf : Leaf) : IO Unit := do
  resetSteps (k_norm_steps / 64)
  let K := kitOf leaf.E leaf.s
  let read := fun (K : Kit) (a : Atom) => match a with
    | .defined t => Atom.defined (K.norm t).1
    | .same t u => Atom.same (K.norm t).1 (K.norm u).1
  let hyps := leaf.s.hyps.zipIdx
  for (h, j) in hyps.drop (hyps.length - k_leaf_facts) do
    say s!"{i} known {(atomOut (read (K.without j) h)).render}"
  say s!"{i} goal {(atomOut (read K leaf.s.goal)).render}"

-- an axiom that says what an intrinsic answers at some arguments, read at every call of it in sight
-- where its premises hold, as a lemma about a function is. one whose right side calls the intrinsic
-- again is a step, which would unfold without end: a proof names that one
def axiomGuards (P : Program) (axioms : List Law) : List (Nat × Nat × Sequent) :=
  axioms.zipIdx.filterMap fun (A, i) =>
    match A.claim with
    | .bin .eq _ _ (.app fn _ _) rhs =>
      match P.functions[fn]? with
      | some F => if F.body.isNone && !rhs.calls fn then some (fn, i, A.sequent) else none
      | none => none
    | _ => none

-- law `k` as read at calls of `fn`: its claim's wrappers unfolded until the call shows, shown from the law
def contractView (E : Scope) (law : Law) (k fn : Nat) : Option (Law × Proof) := Id.run do
  let s := law.sequent
  let K := kitOf E s
  let vars := law.params.map fun (i, ty) => Term.var i ty
  let mut cur := law.claim
  let mut d := Deriv.lemma k vars (vars.map .leaf) ((List.range law.premises.length).map .hyp)
  for _ in List.range 4 do
    if !(appsOf [fn] cur).isEmpty then return some ({ law with claim := cur }, .close d)
    let .app g ty args := cur | return none
    let some F := E.P.functions[g]? | return none
    let some body := F.body | return none
    if g == fn || body.mentions g then return none
    let some ds := args.mapM K.defined? | return none
    d := .trans (.symm (.unfold g ty args ds)) d
    cur := body.subst (substOfList (namesOf F.params) args)
  return none

-- the item just pushed, known under `law`'s assumptions, as a contract of `fn` in component `c`
def Built.contractUnder (B : Built) (fn c : Nat) (law : Law) (opened : Bool) : Built :=
  match B.underUse.getLast? with
  | none => B
  | some use =>
    { B with
      underUse := B.underUse.dropLast ++ [{ use with fn := some fn, contract := some (law.sequent, c), opened }]
      taken := B.taken + mixHash (hash fn) (hash c) }

-- a law proven as the `k`th thing known, read at calls of `fn` by later laws outside component `c`: one
-- under assumptions, the item just pushed, by those making them too
def Built.contractAt (B : Built) (axioms : List Law) (k fn c : Nat) (law : Law) (opened : Bool) : Built :=
  let assuming := !law.assumes.isEmpty
  let opens := fun (B : Built) (index : Nat) =>
    if opened then { B with opened := B.opened ++ [index] } else B
  if !(appsOf [fn] law.claim).isEmpty then
    if assuming then B.contractUnder fn c law opened else
    opens { B with contracts := B.contracts ++ [(fn, k, law.sequent, c)], taken := B.taken + mixHash (hash fn) (hash c) } k else
  -- the law itself is the last of what its own assumptions let a proof read
  let E := if assuming then
      { B.env with known := B.env.known ++ law.assumptions.map Law.sequent ++ scopedFor B.progress.under law }
    else B.env
  match contractView E law (if assuming then E.known.length - 1 else k) fn with
  | some (view, proof) =>
    let index := B.progress.known.length
    let (next, ok) := B.push axioms view proof none none
    if !ok then next else
    if assuming then next.contractUnder fn c view opened else
    opens { next with contracts := next.contracts ++ [(fn, index, view.sequent, c)] } index
  | none => B

-- law line `i`, proven as the `k`th thing known, read at calls of its function by later laws
def Built.contract (B : Built) (axioms : List Law) (extra : Extra) (i k : Nat) (law : Law) : Built :=
  match extra.contracts.find? (·.1 == i) with
  | none => B
  | some (_, fn, c) => B.contractAt axioms k fn c law (extra.openContracts.contains i)

-- the components whose contracts law line `i` does not read
def Extra.blindOf (extra : Extra) (i : Nat) : List Nat := (extra.components.lookup i).getD []

-- every contract proven so far outside the components named
def Built.scopeBlind (B : Built) (blind : List Nat) : Scope :=
  let usable := B.contracts.filter fun (_, _, _, c) => !blind.contains c
  let held := usable.filter fun (_, k, _, _) => !B.opened.contains k
  { B.env with
    guarded := B.env.guarded ++ usable.map fun (fn, k, L, _) => (fn, k, L)
    folded := B.env.folded ++ (held.map (·.1)).eraseDups
    contracted := (held.map (·.1)).eraseDups }

-- what law line `i` searches with: every contract proven before it outside its blind components
def Built.scopeFor (B : Built) (extra : Extra) (i : Nat) : Scope :=
  B.scopeBlind (extra.blindOf i)

-- a law's assumptions known to its own search, after everything else, where `checkOne` puts them: each
-- read at the calls of the first opaque function it names, as an axiom is
def assumingScope (B : Built) (E : Scope) (law : Law) (blind : List Nat := []) : Scope :=
  if law.assumes.isEmpty then E else
  let base := E.known.length
  let guards := law.assumptions.zipIdx.filterMap fun (A, j) =>
    let opaques := (List.range E.P.functions.length).filter fun fn =>
      match E.P.functions[fn]? with
      | some F => F.body.isNone
      | none => false
    let first := fun (fns : List Nat) => ((A.claim :: A.premises).flatMap (appsOf fns)).findSome? fun t => match t with
      | .app fn _ _ => some fn
      | _ => none
    -- else the first function the claim calls, a body that reaches the opaque one
    let named := first opaques <|> first (List.range E.P.functions.length)
    named.map fun fn => (fn, base + j, A.sequent)
  -- then what is known under assumptions this law makes too, where `checkOne` puts it: a lemma read at
  -- its function's calls, a stage in its loop's search, a contract as one known without assumptions is
  let made := ((B.progress.under.zip B.underUse).filter fun (e, _) => law.makes e.1).zipIdx (base + law.assumptions.length)
  let lemmas := made.filterMap fun ((e, use), k) => match use.fn, use.contract with
    | some fn, none => if use.stage then none else some (fn, k, e.2)
    | some fn, some (L, c) => if blind.contains c then none else some (fn, k, L)
    | none, _ => none
  let stages := made.filterMap fun ((e, use), k) => match use.fn with
    | some fn => if use.stage then some (fn, k, e.2) else none
    | none => none
  let held := (made.filterMap fun ((_, use), _) => match use.fn, use.contract with
    | some fn, some (_, c) => if use.opened || blind.contains c then none else some fn
    | _, _ => none).eraseDups
  { E with
    known := E.known ++ law.assumptions.map Law.sequent ++ made.map (·.1.1.2)
    guarded := E.guarded ++ guards ++ lemmas
    stages := E.stages ++ stages
    folded := E.folded ++ held
    contracted := (E.contracted ++ held).eraseDups
    -- a law under them is there for a proof to apply
    index := E.index ++ made.filterMap fun ((_, use), k) => use.tag.map (·, k)
    assumedFrom := base }

-- the functions a law's terms reach, through every body they call
def reachedFns (P : Program) (law : Law) : List Nat :=
  let rec go (fuel : Nat) (seen todo : List Nat) : List Nat :=
    match fuel, todo with
    | 0, _ => seen
    | _, [] => seen
    | fuel + 1, fn :: rest =>
      if seen.contains fn then go fuel seen rest
      else
        let next := match P.functions[fn]? with
          | some F => (F.body.map Term.calls').getD []
          | none => []
        go fuel (fn :: seen) (next ++ rest)
  go 1000000 [] ((law.claim :: law.premises).flatMap Term.calls')

-- what a first search holds as it stands, read only through its proven lemma: each function `law`
-- reaches that a domain or a loop lemma proven so far speaks of, under assumptions it makes or none.
-- a fixed array's element write unfolded, or a loop unrolled round by round, is a value no
-- definedness question reads
def Built.heldFor (B : Built) (jobs : List LemmaJob) (law : Law) : List Nat :=
  let reached := reachedFns B.env.P law
  let proven := jobs.filterMap fun job =>
    if !job.stage && (B.lemmaLines.contains job.n || B.scopedLines.any fun (m, A) => m == job.n && law.makes A) then
      some job.fn
    else none
  proven.eraseDups.filter reached.contains

-- how a lemma line is searched for: with contracts in sight, their calls kept as they stand first, then
-- their bodies read too, and before both with the lemmas proven so far read through
def Built.searchesFor (B : Built) (jobs : List LemmaJob) (env : Scope) (job : LemmaJob) (law : Law) : List (Scope → Option Proof) :=
  let holding := env.contracted.any (reachedFns B.env.P law).contains
  let held := (B.heldFor jobs law).filter (· != job.fn)
  (if held.isEmpty then [] else [fun E => job.search { E with throughLemmas := E.throughLemmas ++ held, holding }]) ++
    (if holding then [fun E => job.search { E with holding := true }] else []) ++ [job.search]

-- a stage, and the lemma again, are searched for only where the loop's lemma was not proven without them
def Built.needs (B : Built) (job : LemmaJob) : Bool := match job.rescues with
  | some plain => !B.lemmaLines.contains plain
  | none => true

def Built.scopeAt (B : Built) (blind : Option (List Nat)) : Scope := match blind with
  | some blind => B.scopeBlind blind
  | none => B.env

-- the lemma lines placed where `here` says, by the law line echoc put each before (none for one it put
-- before every law), each with the contracts proven so far outside its blind components
def Built.lemmasAt (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (jobs : List LemmaJob)
    (here : Option Nat → Bool) : IO Built := do
  let mut B := B
  for job in jobs do
    let slot := extra.lemmaSlots.find? (·.1 == job.n)
    if here (slot.map (·.2.1)) && B.needs job then
      let blind := slot.map (·.2.2)
      let env := B.scopeAt blind
      if let some next ← B.lemmaKept axioms extra withCertificates env job then
        B := next
        continue
      -- the bounds are counts, so a search this checker ran out of before, on the same, runs out again:
      -- the hash as it is of one given every step, the next number of one still left for a law to need
      let print := lemmaPrint B env job.law
      let was := (extra.unproven.find? (·.1 == job.n)).map (·.2)
      if was matches some none || was == some (some print) then continue
      let (few, more) := goes job.limit
      -- one kept that does not read here was found where a law needed it, with what was proven by then
      let next ← if was == some (some (print + 1)) || (extra.lemmas.contains job.n && !more.isEmpty) then pure none
        else B.lemmaSearch axioms withCertificates env job (B.searchesFor jobs env job job.law) few
      match next with
      | some next => B := next
      | none =>
        if withCertificates then say s!"lemma {job.n} unproven {if more.isEmpty then print else print + 1}"
        if !more.isEmpty then B := { B with deferred := B.deferred ++ [{ job, blind, print }] }
  return B

-- the lemma lines left behind that `law` reaches: from what is kept of each, or with `searching`, given
-- every step, after which none is left. whether one was proven
def Built.settle (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (jobs : List LemmaJob)
    (law : Law) (searching : Bool) : IO (Built × Bool) := do
  if B.deferred.isEmpty then return (B, false)
  let reached := reachedFns B.env.P law
  let (due, others) := B.deferred.partition fun d => reached.contains d.job.fn
  let mut B := { B with deferred := others }
  let mut any := false
  for d in due do
    if !B.needs d.job then continue
    let env := B.scopeAt d.blind
    if let some next ← B.lemmaKept axioms extra withCertificates env d.job then
      B := next
      any := true
      continue
    if !searching then
      B := { B with deferred := B.deferred ++ [d] }
      continue
    match ← B.lemmaSearch axioms withCertificates env d.job (B.searchesFor jobs env d.job d.job.law) (goes d.job.limit).2 with
    | some next => B := next; any := true
    | none => if withCertificates then say s!"lemma {d.job.n} unproven {d.print}"
  return (B, any)

-- a lemma line taken under a law's assumptions: known to a later law making them, read at its
-- function's calls there, or a stage of its loop
def Built.pushScoped (B : Built) (axioms : List Law) (law : Law) (proof : Proof) (fn n : Nat) (stage : Bool) :
    Built × Bool :=
  let (next, ok) := B.push axioms law proof none none (some fn)
  if !ok then (next, ok) else
  ({ next.countLemma B fn law with underUse := next.underUse.dropLast ++ [{ fn := some fn, stage }], scopedLines := next.scopedLines ++ [(n, law.assumes)] }, ok)

-- the lemma lines a law with assumptions reaches whose lemma was not proven without them, searched
-- again with those assumptions known: a loop calling a function its constraint says where it answers
-- shows it only so. one taken is known under them, to this law and any later one making them too
def Built.scopedLemmas (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool)
    (jobs : List LemmaJob) (i : Nat) (L : Law) (more : Bool := false) : IO Built := do
  if L.assumes.isEmpty then return B
  let reached := reachedFns B.env.P L
  let mut B := B
  for job in jobs do
    if B.lemmaLines.contains job.n || !reached.contains job.fn || !B.needs job then continue
    -- a stage, and the lemma again, only where the loop's lemma is not proven under them
    if let some plain := job.rescues then
      if B.scopedLines.any (fun (m, A) => m == plain && L.makes A) then continue
    if B.scopedLines.any fun (m, A) => m == job.n && L.makes A then continue
    let steps := goes job.limit
    if more && steps.2.isEmpty then continue
    let law := { job.law with assumes := L.assumes }
    let env := assumingScope B (B.scopeFor extra i) law (extra.blindOf i)
    let kept := (extra.scopedLemmas[(job.n, i)]?).bind fun text => (B.read env text).map (·, text)
    let mut taken := false
    for (proof, text) in kept.toList ++ (← B.stored env law).toList do
      if taken then continue
      let (next, ok) := B.pushScoped axioms law proof job.fn job.n job.stage
      if ok then
        if withCertificates then say s!"scoped-lemma {job.n} {i} {text}"
        B := next
        taken := true
    if taken then continue
    -- as for a lemma line: the hash as it is of one given every step
    let left := (B.scopedDeferred.find? fun (m, k, _) => m == job.n && k == i).map (·.2.2)
    if more && left.isNone then continue
    let print := left.getD (lemmaPrint B env law)
    let was := (extra.unprovenScoped.find? fun (m, k, _) => m == job.n && k == i).map (·.2.2)
    if was matches some none || was == some (some print) then continue
    if !more && !steps.2.isEmpty then B := { B with scopedDeferred := B.scopedDeferred ++ [(job.n, i, print)] }
    if !more && was == some (some (print + 1)) then continue
    say s!"trying scoped-lemma {job.n} {i}"
    let searches := B.searchesFor jobs env job law
    let began ← IO.monoMsNow
    let mut again := false
    for (steps, search) in (if more then steps.2 else steps.1).flatMap fun steps => searches.map (steps, ·) do
      if taken then continue
      freshSearch steps again
      again := true
      let found ← withDeadline k_totality_ms (fun _ => search env)
      sayStats s!"scoped lemma {job.n} {i}"
      if let some (some proof) := found then
        let proof := shareProof proof
        let (next, ok) := B.pushScoped axioms law proof job.fn job.n job.stage
        if ok then
          let text := B.write env law proof
          B.store law text ((← IO.monoMsNow) - began)
          if withCertificates then say s!"scoped-lemma {job.n} {i} {text}"
          B := next
          taken := true
    if !taken && withCertificates then
      say s!"scoped-lemma {job.n} {i} unproven {if more || steps.2.isEmpty then print else print + 1}"
  return B

def conjOf : List Term → Option Term
  | [] => none
  | [p] => some p
  | p :: ps => (conjOf ps).map (.ite p · (.bool false))

-- that every sequence a value holds fits: the value itself, a record's fields, each case's fields
def fitsClaim (P : Program) (shapes : List SeqShape) (t : Term) : Option Term :=
  let fitsSeq := fun (u : Term) => match tyOf u with
    | .data d => (shapes.find? (fun (sh : SeqShape) => sh.d == d)).bind fun sh => sh.fits.map fun f => Term.app f .bool [u]
    | _ => none
  match fitsSeq t with
  | some f => some f
  | none =>
    match tyOf t with
    | .data d => do
      let D ← P.datatypes[d]?
      match D.ctors with
      | [C] => conjOf (C.fields.zipIdx.filterMap fun (fty, j) => fitsSeq (.match fty t [.field 0 j fty]))
      | ctors =>
        let arms := ctors.map fun (C : Constructor) =>
          (conjOf (C.fields.zipIdx.filterMap fun (fty, j) => fitsSeq (.field 0 j fty))).getD (.bool true)
        if arms.all (· matches .bool true) then none else some (.match .bool t arms)
    | _ => none

-- that a recursive function's answer fits wherever its arguments do: by induction on the length of
-- a sequence it is handed or on an integer it counts or divides down, the step being `grow` keeping what fitted. a law about the answer may then
-- take it apart, `take(s, count(s))` being `s` only for a sequence that fits
def fitsOfRecursion (E : Scope) (shapes : List SeqShape) (F : Function) (fn : Nat) : Option (Law × (Unit → Option Proof)) := do
  let call := Term.app fn F.result (F.params.map fun (i, ty) => .var i ty)
  let claim ← fitsClaim E.P shapes call
  let premises := F.params.filterMap fun (i, ty) => fitsClaim E.P shapes (.var i ty)
  let law : Law := { params := F.params, premises, claim }
  let s := law.sequent
  let calls := (F.body.map (appsOf [fn])).getD []
  some (law, fun _ => F.params.zipIdx.findSome? fun ((x, ty), n) => do
    let handed := calls.filterMap fun c => match c with
      | .app _ _ args => args[n]?
      | _ => none
    -- what every call hands on as it came shrinks at none of them
    if handed.all (·.sameAs (.var x ty)) then none
    let measure ← match ty with
      | .data d => do
        let sh ← shapes.find? (·.d == d)
        let count ← sh.count
        some (Term.app count (.int sh.w false) [.var x ty])
      -- an integer a number is taken off or divides at every call
      | .int _ false =>
        let shrinks := handed.all fun a => match a with
          | .bin .sub _ _ y (.int ..) | .bin .div _ _ y (.int ..) => y.sameAs (.var x ty)
          | _ => false
        if shrinks then some (Term.var x ty) else none
      | _ => none
    let (E', body, locals, wrap) ← induction E [] s measure (namesOf s.vars) (some fn)
    wrap <$> solve E' locals body 2 2)

-- once contract `i` of `fn` is proven, what its answer is handed with, a contract in the same component,
-- from what echoc says a law's argument is handed with: of a producer, whose contract is its type's
-- invariant, that it is handed so wherever its arguments are; then that it fits wherever they are, then
-- that it fits where this contract holds. each is searched for once for every contract of `fn`, and
-- the first proven is read at its calls
def Built.fitsOf (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (i fn c : Nat)
    (contract : Law) (opened : Bool) : IO Built := do
  let A := contract.assumes
  -- one shown under assumptions this contract makes is there for every law that makes this contract's
  let has := fun (l : List (Nat × List Assumption)) => l.any fun (f, under) => f == fn && contract.makes under
  if extra.skippedFits.contains fn || has B.handing || (has B.fitting && has B.unhanded) then return B
  let some (premises, handedParts, fittingParts) := extra.handed.lookup i | return B
  let some F := B.env.P.functions[fn]? | return B
  let some view := (if (appsOf [fn] contract.claim).isEmpty then (contractView B.env contract 0 fn).map (·.1) else some contract)
    | return B
  let wherever := fun (parts : List Term) => (conjOf parts).map fun claim => ({ params := F.params, premises, claim, assumes := A } : Law)
  -- all a law's argument is handed with only of a producer: an ordinary function's answer mostly grows
  -- from an argument, a pad to a width, and a search for a bound that does not hold spends every step
  let handed := if opened then wherever handedParts else none
  let fitting := conjOf fittingParts
  let anywhere := if has B.fitting || fittingParts.length == handedParts.length then none else wherever fittingParts
  -- the same claim at the arguments this contract's call has
  let here : Option Law := if opened || has B.fitting then none else do
    let .app _ _ args ← (appsOf [fn] view.claim).head? | none
    let claim ← fitting
    some { view with claim := claim.subst (substOfList (namesOf F.params) args) }
  let index := B.progress.known.length
  -- an answer holding a sequence, shown handed as a law's argument is, holds the call as it stands, a
  -- producer's included: what its body says past that is read only for a gap it leaves open. one holding
  -- none is read as before, its body being what a law about its values needs
  let taken := fun (next : Built) (L : Law) (kind : Nat) =>
    let read := opened && (kind != 0 || fittingParts.isEmpty)
    let next := { next with fitted := next.fitted ++ [i] }
    if !A.isEmpty then next.contractUnder fn c L read else
    let next := { next with contracts := next.contracts ++ [(fn, index, L.sequent, c)] }
    if read then { next with opened := next.opened ++ [index] } else next
  -- what proving each says of `fn` for every contract after this one
  let mark := fun (next : Built) (kind : Nat) => match kind with
    | 0 => { next with handing := next.handing ++ [(fn, A)], fitting := next.fitting ++ [(fn, A)] }
    | 1 => { next with fitting := next.fitting ++ [(fn, A)] }
    | _ => next
  -- a certificate a run before kept for a later kind says the earlier ones were not shown then
  let missed := fun (next : Built) (kind : Nat) =>
    let next := if kind > 0 && handed.isSome then { next with unhanded := next.unhanded ++ [(fn, A)] } else next
    if kind > 1 && anywhere.isSome then { next with unfitting := next.unfitting ++ [(fn, A)] } else next
  let candidates := (if has B.unhanded then [] else handed.toList.map (·, 0)) ++ anywhere.toList.map (·, 1) ++
    here.toList.map (·, 2)
  -- the certificate a run before took, when it still checks, for the first it proves
  let env := assumingScope B (B.scopeFor extra i) { contract with claim := .bool true } (extra.blindOf i)
  if let some text := extra.cachedFits[i]? then
    if let some proof := B.read env text then
      for (L, kind) in candidates do
        let (next, ok) := B.push axioms L proof none none
        if ok then
          if withCertificates then say s!"fits {i} {text}"
          return missed (mark (taken next L kind) kind) kind
  let search := fun (B : Built) (L : Law) (kind : Nat) => do
    match ← asideLaw extra withCertificates B env L s!"fits {fn}" with
    | some proof =>
      let (next, ok) := B.push axioms L proof none none
      if ok && withCertificates then say s!"fits {i} {B.write env L proof}"
      return if ok then some (taken next L kind) else none
    | none => return none
  let mut B := B
  for (L, kind) in candidates do
    -- a general claim not shown for one contract is not shown for the next
    if kind == 1 && has B.unfitting then continue
    match ← search B L kind with
    | some next => return mark next kind
    | none =>
      B := match kind with
        | 0 => { B with unhanded := B.unhanded ++ [(fn, A)] }
        | 1 => { B with unfitting := B.unfitting ++ [(fn, A)] }
        | _ => B
  return B

-- once contract `i` of `fn` bounds the length of what it answers, that the answer is handed as a law's
-- argument is wherever the bound lies below half the address space: the law and what `fn` answers
-- fitting read, a contract in the same component. searched only where a fits lemma of `fn` was taken
def Built.boundedOf (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (i fn c : Nat)
    (contract : Law) : IO Built := do
  let has := fun (l : List (Nat × List Assumption)) => l.any fun (f, under) => f == fn && contract.makes under
  if extra.skippedFits.contains fn || has B.handing || !has B.fitting && !B.fitted.contains i then return B
  let some (premises, handedParts) := extra.bounded.lookup i | return B
  let some claim := conjOf handedParts | return B
  let L : Law := { params := contract.params, premises, claim, assumes := contract.assumes }
  let index := B.progress.known.length
  let taken := fun (next : Built) =>
    if !L.assumes.isEmpty then next.contractUnder fn c L false
    else { next with contracts := next.contracts ++ [(fn, index, L.sequent, c)] }
  -- the law itself is read, though it is of the component this lemma is in
  let blind := (extra.blindOf i).filter (· != c)
  let env := assumingScope B (B.scopeBlind blind) L blind
  if let some text := extra.cachedBounded[i]? then
    if let some proof := B.read env text then
      let (next, ok) := B.push axioms L proof none none
      if ok then
        if withCertificates then say s!"bounded {i} {text}"
        return taken next
  match ← asideLaw extra withCertificates B env L s!"fits {fn}" with
  | some proof =>
    let (next, ok) := B.push axioms L proof none none
    if ok && withCertificates then say s!"bounded {i} {B.write env L proof}"
    return if ok then taken next else B
  | none => return B

-- what the answer of the function law line `i` is a contract of is handed with
def Built.fitsOfContract (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (i : Nat)
    (contract : Law) : IO Built :=
  match extra.contracts.find? (·.1 == i) with
  | some (_, fn, c) => do
    let next ← B.fitsOf axioms extra withCertificates i fn c contract (extra.openContracts.contains i)
    next.boundedOf axioms extra withCertificates i fn c contract
  | none => pure B

-- instance line `n`, its generic law taken: the map completed by walking the two side by side, each
-- answer at the instance shown total and each assumption shown there, then the item itself. what the
-- builder adds is only offered: the instance stands where `instCheck` takes it
def Built.instance (B : Built) (axioms : List Law) (extra : Extra) (withCertificates : Bool) (laws : List NamedLaw) (n : Nat)
    (I : NamedInstance) : IO Built := do
  let P := B.env.P
  -- why one is not taken, on stderr where `--stats` asked
  let unproven := fun (B : Built) (why : String) => do
    if ← statsWanted.get then IO.eprintln s!"instance {n} {why}"
    say s!"instance {n} unproven"
    return B
  let some L := laws[I.line]? | unproven B "names no law"
  let generic := B.progress.generic.reverse.find? fun (_, G) =>
    G.sameStatement L.law && G.assumes.length == L.law.assumes.length
  let some (j, G) := generic | unproven B "its generic law was not taken"
  if extra.skippedInstances.contains n then unproven B "skipped" else
  let some M := instanceMap P G I.stated I.map | unproven B "has no map"
  let M := completeForAssumptions P G B.progress.known M
  let mut B := B
  let mut M := M
  let side := fun (B : Built) (env : Scope) (law : Law) (what : String) (search : Unit → Option Proof) =>
    asideSolve extra withCertificates B env law what search
  -- a value of each handed sort, shown to have one and each premise shown of it
  let mut handed := []
  for (τ, z, ps, _) in M.handed do
    let some t := witnessTerm P τ | return ← unproven B "has no handed value"
    handed := handed ++ [(τ, z, ps, t)]
    for law in definedLaw τ t :: ps.map (witnessLaw z · t) do
      if B.progress.known.any (law.sequent.beq ·) then continue
      let env := B.env
      if let some proof ← side B env law s!"instance {n}" fun _ => solve env [] law.sequent env.depth then
        B := (B.push axioms law proof none none).1
  M := { M with handed }
  -- each answer at the instance answers at every handed argument, and hands a handed answer back
  for (g, g') in instanceAnswers P M do
    let some F := P.functions[g]? | continue
    let some F' := P.functions[g']? | continue
    let premises := M.handedPremises F.params
    let law := Law.totalOf F' g' premises
    if !(B.progress.known.any (law.sequent.beq ·) || extra.skippedTotality.contains g') then
      let env := B.env
      let search := fun (_ : Unit) =>
        if !premises.isEmpty then solve env [] law.sequent env.depth else
        match F'.body with
        | some body => if body.calls g' then totalityProof env F' g' else solve env [] law.sequent env.depth
        | none => none
      if let some proof ← side B env law s!"totality {g'}" search then
        B := (B.push axioms law proof none (if premises.isEmpty then some g' else none)).1
    if let some (z, ps) := M.handedPred F.result then
      for p in ps do
        let keeps := Law.keepsOf F' g' z p premises
        if B.progress.known.any (keeps.sequent.beq ·) then continue
        let env := B.env
        if let some proof ← side B env keeps s!"totality {g'}" fun _ => solve env [] keeps.sequent env.depth then
          B := (B.push axioms keeps proof none none).1
  -- each answer read where its domain holds hands a handed answer back wherever it has one
  for (g, _, _) in M.domains do
    let some g' := M.fns.lookup g | continue
    let some F := P.functions[g]? | continue
    let some F' := P.functions[g']? | continue
    if let some (z, ps) := M.handedPred F.result then
      let premises := M.handedPremises F.params ++ [Law.definedCall F' g']
      for p in ps do
        let keeps := Law.keepsOf F' g' z p premises
        if B.progress.known.any (keeps.sequent.beq ·) then continue
        let env := B.env
        if let some proof ← side B env keeps s!"totality {g'}" fun _ => solve env [] keeps.sequent env.depth then
          B := (B.push axioms keeps proof none none).1
  -- each assumption of the generic law, at the instance
  for A in G.assumptions do
    let some A' := A.instAssumed M P | continue
    if B.progress.known.any (A'.sequent.beq ·) then continue
    let env := B.scopeBlind []
    if let some proof ← side B env A' s!"instance {n}" fun _ => solve env [] A'.sequent env.depth then
      B := (B.push axioms A' proof none none).1
    else if ← statsWanted.get then IO.eprintln s!"instance {n} assumption not shown"
  let k := B.progress.known.length
  let progress := B.progress.stepInst P axioms j M I.stated
  let ok := progress.verdicts.getLast? == some true
  -- a proof applying the generic law at this type names this line, numbered after every law line
  let index := if ok then B.env.index ++ [(axioms.length + laws.length + n, k)] else B.env.index
  B := { B with progress, env := if ok then { B.env with known := progress.known, index } else B.env }
  if ok then
    if let some (_, fn, c) := extra.instanceContracts.find? (·.1 == n) then
      B := B.contractAt axioms k fn c I.stated false
  if !ok then
    if ← statsWanted.get then
      let known := B.progress.known
      let fuel := P.functions.length + 1
      let strict := reachFrom P fuel (G.assumptions.flatMap fun A => A.terms.flatMap Term.calls')
      let byAxioms := reachFrom P fuel (axioms.flatMap fun A => A.terms.flatMap Term.calls')
      let parts : List (String × Bool) := [
        ("wellFormed", G.wellFormed P && G.assumptions.all (Law.wellFormed P)), ("data", dataOk P M),
        ("handed", handedOk P M known), ("domains", domainsOk P M),
        ("corr", M.fns.all fun (g, g') => corrOk P M known g g'),
        ("stated", match G.inst M with | some L => L.sameStatement I.stated | none => false),
        ("assumed", G.assumptions.all fun A => A.terms.all (Term.eqFree M strict) &&
          match A.instAssumed M P with | some A' => known.any (A'.sequent.beq ·) | none => false),
        ("closed", closedIn P strict (Term.eqFree M strict)),
        ("axioms", byAxioms.all fun g => !M.answer P g && (M.partOf g).isNone)]
      IO.eprintln s!"instance {n} fails {(parts.filter (!·.2)).map (·.1)}"
      for (g, g') in M.fns do
        if !corrOk P M known g g' then IO.eprintln s!"instance {n} corr {g} {g'}"
    return ← unproven B "refused by the checker"
  say s!"instance {n} proven"
  return B

-- why no law of a program is checked, for whoever reads it. the gate itself is the checker's
def refusedProgram (p : Problem) : String := Id.run do
  let P := p.program
  let T := P.values
  for (D, d) in P.datatypes.zipIdx do
    if (Ty.valueIn T (.data d)).isNone then return s!"no value of '{D.name}' can exist"
  for (F, fn) in P.functions.zipIdx do
    if !(namesOf F.params).Nodup then return s!"the function '{F.name}' names a parameter twice"
    if F.body.isNone && (F.result.valueIn T).isNone then return s!"no answer of '{F.name}' can exist"
    if let some b := F.body then
      if typeOf P (paramCtx F.params) [] b != some F.result then return s!"the function '{F.name}', number {fn}, is not well typed"
  for A in p.axioms do
    if !A.law.wellFormed P then return s!"the axiom '{A.name}' is not well formed"
  return "the program is not well formed"

-- false when the program is one no law is checked of
def check (p : Problem) (extra : Extra) (withCertificates : Bool) : IO Bool := do
  let axioms := p.axioms.map (·.law)
  let E : Scope :=
    { P := p.program
      known := axioms.map Law.sequent
      guarded := axiomGuards p.program axioms
      index := (List.range axioms.length).map fun i => (i, i)
      seqs := extra.sequences.filterMap fun sh => sh.mismatch.map fun mm => (sh.d, mm, sh.w)
      folded := extra.sequences.filterMap (·.grow)
      theory := extra.sequences.flatMap fun sh =>
        [sh.count, sh.fits, sh.get, sh.set, sh.take, sh.drop, sh.cat, sh.less, sh.mismatch, sh.grow].filterMap id
      loops := extra.invariants.map (·.1)
      loopLemmas := extra.invariants.filterMap fun (fn, premises, claim, kind) => do
        let F ← p.program.functions[fn]?
        let (ms, staged) ← kind
        if staged then none
        let premises ← (list premises >>= fun ps => ps.mapM term).toOption
        let claim ← (term claim).toOption
        let measures ← (list ms >>= fun ms => ms.mapM term).toOption
        some (fn, { params := F.params, premises, claim }, measures) }
  let names := namingIn p.program
  let naming : Naming := { names with known := (E.known.map names.names.sequent).toArray }
  let mut B : Built := { env := E, progress := Progress.start p.program axioms, naming, axioms }
  if !B.progress.gate then
    say s!"error {refusedProgram p}"
    return false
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
          !partialByTheory.contains fn && !extra.skippedTotality.contains fn then
        let env := B.env
        if let some proof ← asideSolve extra withCertificates B env (totality F fn) s!"totality {fn}" fun _ => totalityProof env F fn then
          B := (B.push axioms (totality F fn) proof none (some fn)).1
    | none => pure ()
  -- a recursive function answering a sequence answers one that fits, once the checker agrees
  for (F, fn) in p.program.functions.zipIdx do
    match F.body with
    | some body =>
      -- a loop answers a record of how it ended, which its own lemma speaks of. another recursion's holds
      -- what it wrote through a borrow
      let loop := extra.invariants.any fun (f, _, claim, _) => f == fn && !(match claim with
        | .list [.atom "o", .atom "eq", _, _, x, y] => x.render == y.render
        | _ => false)
      let answersSequence := match F.result with
        | .data d => extra.sequences.any (·.d == d) ||
            !loop && (fitsClaim p.program extra.sequences (.app fn F.result [])).isSome
        | _ => false
      if body.calls fn && !partialByTheory.contains fn && answersSequence then
        let env := B.env
        if let some (law, search) := fitsOfRecursion env extra.sequences F fn then
          if let some proof ← asideSolve extra withCertificates B env law s!"fits {fn}" search then
            B := (B.push axioms law proof none none (some fn)).1
    | none => pure ()
  -- each lemma line by its position, counted over every kind in the order they are listed
  let mut n := 0
  let mut jobs : Array LemmaJob := #[]
  -- a partial function is defined where echoc says it is, once the checker agrees
  for (fn, premises) in extra.domains do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term) with
    | some F, .ok premises =>
      let law := { totality F fn with premises }
      jobs := jobs.push { n, fn, law, search := fun env => solve env [] law.sequent env.depth }
    | _, _ => pure ()
    n := n + 1
  -- a loop holds what its invariants say wherever they hold where it starts, once the checker agrees,
  -- and a round keeps each of its stages
  -- the line of each loop's lemma read without stages, which its stages and its staged lemma rescue
  let mut plain : List (Nat × Nat) := []
  for (fn, premises, claim, kind) in extra.invariants do
    match p.program.functions[fn]?, (list premises >>= fun ps => ps.mapM term), term claim,
        (match kind with
         | some (ms, staged) => (fun ms => some (ms, staged)) <$> (list ms >>= fun ms => ms.mapM term)
         | none => .ok none) with
    | some F, .ok premises, .ok claim, .ok (some (measures, staged)) =>
      let law : Law := { params := F.params, premises, claim }
      let rescues := if staged then plain.lookup fn else none
      if !staged then plain := (fn, n) :: plain
      jobs := jobs.push { n, fn, law, search := fun env => loopProof env law fn measures, rescues }
    | some F, .ok premises, .ok claim, .ok none =>
      let law : Law := { params := F.params, premises, claim }
      jobs := jobs.push { n, fn, law, search := fun env => stageProof env law fn, stage := true, rescues := plain.lookup fn }
    | _, _, _, _ => pure ()
    n := n + 1
  -- a loop's lemma that stages may rescue fails early, the lemma again having all the steps
  let staged := (jobs.toList.filter (·.stage)).map (·.fn)
  let lemmaJobs := jobs.toList.map fun job =>
    if !job.stage && job.rescues.isNone && staged.contains job.fn then { job with limit := k_first_steps } else job
  B ← B.lemmasAt axioms extra withCertificates lemmaJobs (·.isNone)
  -- each law answered as soon as it is settled, so a run that stops partway still says what it
  -- settled: the verdict is the last item's, which no later item can change
  let verdict (i : Nat) (ok : Bool) (text : Unit → String) : IO Unit :=
    if ok then say (if withCertificates then s!"{i} proven {text ()}" else s!"{i} proven")
    else say s!"{i} unproven"
  for (L, i) in p.laws.zipIdx do
    B ← B.lemmasAt axioms extra withCertificates lemmaJobs (· == some i)
    B ← B.scopedLemmas axioms extra withCertificates lemmaJobs i L.law
    let mut scope := assumingScope B B.env L.law
    let mut offered := extra.certificates[i]?.bind fun text => (B.read scope text).map (·, text)
    let cached := extra.cached[i]?
    -- one kept that does not read may speak of a lemma found only where a law needed it
    if offered.isNone && (extra.certificates.contains i || (cached.bind (B.read scope ·)).isNone) then
      let (next, any) ← B.settle axioms extra withCertificates lemmaJobs L.law false
      if any then
        B := next
        scope := assumingScope B B.env L.law
        offered := extra.certificates[i]?.bind fun text => (B.read scope text).map (·, text)
    let kept := if offered.isSome then [] else (cached.bind fun text => (B.read scope text).map (·, text)).toList
    -- a law echoc asks to refute has nothing to search for, nor one a run before this one stopped on
    let refuting := extra.refutations.any (·.1 == i) || extra.skipped.contains i
    let tag := some (axioms.length + i)
    match offered with
    | some (proof, text) =>
      let env := scope
      let k := B.progress.known.length
      let (next, ok) := B.push axioms L.law proof tag none
      B := if ok then next.contract axioms extra i k L.law else next
      -- why a certificate from outside was refused, for whoever wrote it
      if !ok then say s!"{i} why {explainLaw env.P env.known L.law proof}"
      verdict i ok fun _ => text
      if ok then B ← B.fitsOfContract axioms extra withCertificates i L.law
    | none =>
      -- a certificate kept saves the search only when it still checks
      let mut tried := B
      let mut taken : Option String := none
      let k := B.progress.known.length
      for (proof, text) in kept do
        let (next, ok) := tried.push axioms L.law proof tag none
        tried := next
        if ok then taken := some text
      if taken.isNone && !extra.refutations.any (·.1 == i) then
        if let some (proof, text) ← tried.stored scope L.law then
          let (next, ok) := tried.push axioms L.law proof tag none
          tried := next
          if ok then taken := some text
      if let some text := taken then
        B := tried.contract axioms extra i k L.law
        verdict i true fun _ => text
        B ← B.fitsOfContract axioms extra withCertificates i L.law
      else
        -- a cached certificate that failed stays an item, so the verdicts stay `checkEach`'s
        B := tried
        let scopeNow := fun (B : Built) => assumingScope B (B.scopeFor extra i) L.law (extra.blindOf i)
        let mut env := scopeNow B
        let mut proof := refused
        let mut built := false
        let began ← IO.monoMsNow
        let mut stop : Option Stop := none
        -- everything this search reads: on the same, one that ran out of its counts runs out again
        let explained := ((extra.explains.lookup i).map (·.render)).getD ""
        let fp := mixHash (mixHash B.taken env.guardedHash) (mixHash (sequentHash L.law.sequent) (mixHash (hash L.hint.render) (hash explained)))
        let recalled := extra.exhausted.contains (i, fp.toNat)
        -- a law an instance line already stated, as it stands: shown by it, with nothing to search for
        let stated := if L.law.assumes.isEmpty then B.progress.known.findIdx? (·.beq L.law.sequent) else none
        if let some j := stated then
          let vars := L.law.params.map fun (v, ty) => Term.var v ty
          proof := .close (.lemma j vars (vars.map .leaf) ((List.range L.law.premises.length).map .hyp))
          built := true
        else if !refuting && !recalled then
          say s!"trying law {i}"
          let reached := reachedFns B.env.P L.law
          let waiting := B.deferred.any (fun d => reached.contains d.job.fn) || B.scopedDeferred.any (·.2.1 == i)
          -- first with the domains it reaches held, where only where they answer matters
          let throughOf := fun (B : Built) (env : Scope) => { env with throughLemmas := env.throughLemmas ++ B.heldFor lemmaJobs L.law }
          let holds := !(B.heldFor lemmaJobs L.law).isEmpty
          -- what is said of a law no turn proves is where the search with nothing held stopped. the last
          -- turns read the lemmas left behind too, which only a law these few steps do not prove pays for
          let few := if holds then [(true, k_first_steps), (false, k_first_steps), (true, k_norm_steps / 2)]
            else if waiting then [(false, k_first_steps), (false, k_norm_steps / 2)] else []
          let mut again := false
          for (through, steps) in few do
            if built then continue
            let found ← searchLaw (if through then throughOf B env else env) L.law L.hint s!"law {i}" steps again
            again := true
            if let some (.ok found) := found then proof := shareProof found; built := true
          let mut settled := false
          if waiting && !built then
            let (next, any) ← B.settle axioms extra withCertificates lemmaJobs L.law true
            let known := next.progress.known.length + next.progress.under.length
            B ← next.scopedLemmas axioms extra withCertificates lemmaJobs i L.law (more := true)
            settled := any || B.progress.known.length + B.progress.under.length != known
            env := scopeNow B
          let holds := !(B.heldFor lemmaJobs L.law).isEmpty
          let turns := (if holds && settled then [(true, k_norm_steps / 2, false)] else []) ++ [(false, k_norm_steps, true)] ++
            (if holds then [(true, k_norm_steps, false)] else [])
          for (through, steps, telling) in turns do
            if built then continue
            let found ← searchLaw (if through then throughOf B env else env) L.law L.hint s!"law {i}" steps again
            again := true
            match found with
            | some (.ok found) => proof := shareProof found; built := true; stop := none
            | some (.error st) => if telling then stop := some st
            | none => pure ()
        let took := (← IO.monoMsNow) - began
        let k := B.progress.known.length
        let (next, ok) := B.push axioms L.law proof tag none
        let certificate := if ok then B.write env L.law proof else ""
        if ok then B.store L.law certificate took
        B := if ok then next.contract axioms extra i k L.law else next
        -- a certificate the builder made and the checker refused: which step, for whoever reads why
        if built && !ok then say s!"{i} why {explainLaw env.P env.known L.law proof}"
        verdict i ok fun _ => certificate
        if ok then B ← B.fitsOfContract axioms extra withCertificates i L.law
        -- where a search stopped, for echoc to say. never a verdict: a law is unproven by its line alone
        if let some st := stop then
          if !ok then
            let st ← explainStop extra i st
            say s!"{i} stopped ({" ".intercalate (st.path.map toString)}) {st.what} {st.index}"
            -- only where the search itself ran out: a step's own stop names what was not shown
            if st.what == "goal" then
              if let some leaf := st.leaf then sayLeaf i leaf
            -- what the search read, for echoc to keep: on the same it would run out again
            say s!"{i} exhausted {fp.toNat}"
        -- echoc says again what the search that ran out said
        if recalled && !ok then say s!"{i} recalled"
    -- the instances of this law at the types of the program, read at calls by the laws after it
    for (I, k) in p.instances.zipIdx do
      if I.line == i then
        B ← B.instance axioms extra withCertificates p.laws k I
  -- a lemma echoc placed after every law is read by none, and still proven for the store
  B ← B.lemmasAt axioms extra withCertificates lemmaJobs fun slot => match slot with
    | some line => line ≥ p.laws.length
    | none => false
  -- assignments, each judged by the evaluator alone
  let tried (pairs : List (Nat × SExp)) (judge : Law → List Value → Bool) (word : String) : IO Unit := do
    for (i, vals) in pairs do
      match p.laws[i]?, (list vals >>= fun vs => vs.mapM valueIn) with
      | some L, .ok vs => if judge L.law vs then say s!"{i} {word}"
      | _, _ => pure ()
  tried extra.refutations (refutes p.program k_eval_fuel) "refuted"
  tried extra.witnesses (witnesses p.program k_eval_fuel) "witnessed"
  -- premises that never all hold, once the checker takes a proof of `false` from them
  for i in extra.vacuous do
    if let some L := p.laws[i]? then
      let law := { L.law with claim := .bool false }
      let env := B.env
      say s!"trying vacuous {i}"
      freshSearch
      if let some (.ok proof) ← withDeadline k_search_ms (fun _ => certify env law (.atom "done")) then
        let (next, ok) := B.push axioms law (shareProof proof) none none
        B := next
        if ok then say s!"{i} vacuous"
  return true

def evaluate (p : Problem) (extra : Extra) : IO Unit := do
  for e in extra.evals do
    match term e with
    | .ok t =>
      match evalClosed p.program 100000 t with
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
      statsWanted.set (rest.contains "--stats")
      let offered := extras text
      storeAt.set offered.store
      let checked ← check p offered (rest.contains "--certificates")
      -- a search past its deadline is still running, and returning from main would wait for it
      (← IO.getStdout).flush
      IO.Process.exit (if checked then 0 else 2)
    | ["eval"] => evaluate p (extras text); return 0
    | _ =>
      IO.eprintln "usage: echo-checker check [--certificates] [--stats] | eval"
      return 2
