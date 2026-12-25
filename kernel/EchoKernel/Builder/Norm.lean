import EchoKernel.Logic.Check
import EchoKernel.Builder.Linear
import Std.Data.HashSet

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
  -- learned again under every hypothesis, an `if` whose test a later one decided
  again : Bool := false

-- the builder's syntactic equality: two terms are one where their stored hashes are, so comparing
-- never walks a term. a collision makes the builder write a step about the wrong term, which the checker
-- refuses with `beq`, the equality it trusts: it costs a proof, the same one on every machine, never a
-- verdict
def _root_.EchoKernel.Term.sameAs (a b : Term) : Bool := a.digest == b.digest

def _root_.EchoKernel.Atom.sameAs : Atom → Atom → Bool
  | .defined t, .defined t' => t.sameAs t'
  | .same t u, .same t' u' => t.sameAs t' && u.sameAs u'
  | _, _ => false

-- a term as a memo's key, by its stored hash as everywhere in the builder
structure TermKey where
  t : Term

instance : BEq TermKey := ⟨fun a b => a.t.sameAs b.t⟩
instance : Hashable TermKey := ⟨fun k => k.t.digest⟩

-- a term, by its stored hash alone, under what a kit knew: a key to what the memo could not show. never
-- walked, so a lookup costs nothing whatever the term's size. a collision only answers that nothing was
-- found, the same on every machine: it costs a proof, never puts a wrong step in a certificate
structure StateKey where
  digest : UInt64
  state : UInt64
  deriving BEq, Hashable

-- what a kit showed defined, valid in its sequent, and what it could not show under what it knew
structure DefinedTable where
  shown : Std.HashMap TermKey Deriv := {}
  failed : Std.HashSet StateKey := {}
  -- what a theory call was rewritten to, and the calls no fact rewrote under what the kit knew
  rewritten : Std.HashMap TermKey (Term × Deriv) := {}
  kept : Std.HashSet StateKey := {}
  -- what a call reduced to, or that it did not, under what the kit knew
  reduced : Std.HashMap StateKey (Option (Term × Deriv)) := {}
  -- what a term normalized to, under what the kit knew
  normed : Std.HashMap StateKey (Term × Option Deriv) := {}

abbrev DefinedMemo := IO.Ref DefinedTable

@[never_extract] unsafe def freshMemoImpl {α : Type} (_ : α) : Option DefinedMemo :=
  some (unsafeBaseIO (IO.mkRef {}))

-- a memo of its own for a kit of one sequent. takes the sequent so no two kits share one
@[never_extract, implemented_by freshMemoImpl]
opaque freshMemo {α : Type} (x : α) : Option DefinedMemo

@[never_extract] unsafe def forkMemoImpl {α : Type} (m : Option DefinedMemo) (_ : α) : Option DefinedMemo :=
  match m with
  | some r => some (unsafeBaseIO do IO.mkRef (← r.get))
  | none => some (unsafeBaseIO (IO.mkRef {}))

-- a memo of its own for a kit of a sequent extending the one `m` was kept for, holding what `m` holds:
-- what it showed there holds here, and what this kit shows is not seen by `m`'s, whose sequent may
-- be extended another way
@[never_extract, implemented_by forkMemoImpl]
opaque forkMemo {α : Type} (m : Option DefinedMemo) (x : α) : Option DefinedMemo

@[never_extract] unsafe def memoDefinedImpl (m : Option DefinedMemo) (t : Term) (state : UInt64)
    (compute : Unit → Option Deriv) : Option Deriv :=
  match m with
  | none => compute ()
  | some r =>
    let k : TermKey := ⟨t⟩
    match unsafeBaseIO (r.modifyGet fun tbl => ((tbl.shown[k]?, tbl.failed.contains ⟨t.digest, state⟩), tbl)) with
    | (some d, _) => some d
    | (none, true) => none
    | (none, false) =>
      let found := compute ()
      match found with
      | some d => unsafeBaseIO (do r.modify (fun tbl => { tbl with shown := tbl.shown.insert k d }); return found)
      | none => unsafeBaseIO (do r.modify (fun tbl => { tbl with failed := tbl.failed.insert ⟨t.digest, state⟩ }); return found)

-- `compute`'s derivation that `t` is defined, from the memo once it has one
@[never_extract, implemented_by memoDefinedImpl]
opaque memoDefined (m : Option DefinedMemo) (t : Term) (state : UInt64) (compute : Unit → Option Deriv) : Option Deriv

@[never_extract] unsafe def memoRewriteImpl (m : Option DefinedMemo) (t : Term) (state : UInt64)
    (compute : Unit → Option (Term × Deriv)) : Option (Term × Deriv) :=
  match m with
  | none => compute ()
  | some r =>
    let k : TermKey := ⟨t⟩
    match unsafeBaseIO (r.modifyGet fun tbl => ((tbl.rewritten[k]?, tbl.kept.contains ⟨t.digest, state⟩), tbl)) with
    | (some found, _) => some found
    | (none, true) => none
    | (none, false) =>
      let found := compute ()
      match found with
      | some f => unsafeBaseIO (do r.modify (fun tbl => { tbl with rewritten := tbl.rewritten.insert k f }); return found)
      | none => unsafeBaseIO (do r.modify (fun tbl => { tbl with kept := tbl.kept.insert ⟨t.digest, state⟩ }); return found)

@[never_extract] unsafe def memoReduceImpl (m : Option DefinedMemo) (t : Term) (state : UInt64)
    (compute : Unit → Option (Term × Deriv)) : Option (Term × Deriv) :=
  match m with
  | none => compute ()
  | some r =>
    let k : StateKey := ⟨t.digest, state⟩
    match unsafeBaseIO (r.modifyGet fun tbl => (tbl.reduced[k]?, tbl)) with
    | some found => found
    | none =>
      let found := compute ()
      unsafeBaseIO (do r.modify (fun tbl => { tbl with reduced := tbl.reduced.insert k found }); return found)

-- `compute`'s reduction of a call, from the memo once it has one under the same state
@[never_extract, implemented_by memoReduceImpl]
opaque memoReduce (m : Option DefinedMemo) (t : Term) (state : UInt64) (compute : Unit → Option (Term × Deriv)) :
  Option (Term × Deriv)

@[never_extract] unsafe def memoNormImpl (m : Option DefinedMemo) (t : Term) (state : UInt64)
    (compute : Unit → Term × Option Deriv) : Term × Option Deriv :=
  match m with
  | none => compute ()
  | some r =>
    let k : StateKey := ⟨t.digest, state⟩
    match unsafeBaseIO (r.modifyGet fun tbl => (tbl.normed[k]?, tbl)) with
    | some found => found
    | none =>
      let found := compute ()
      unsafeBaseIO (do r.modify (fun tbl => { tbl with normed := tbl.normed.insert k found }); return found)

-- `compute`'s normal form of a term, from the memo once it has one under the same state
@[never_extract, implemented_by memoNormImpl]
opaque memoNorm (m : Option DefinedMemo) (t : Term) (state : UInt64) (compute : Unit → Term × Option Deriv) :
  Term × Option Deriv

-- `compute`'s rewrite of a call by a fact of the theory, from the memo once it has one
@[never_extract, implemented_by memoRewriteImpl]
opaque memoRewrite (m : Option DefinedMemo) (t : Term) (state : UInt64) (compute : Unit → Option (Term × Deriv)) :
  Option (Term × Deriv)

partial def strictPartsOf (t : Term) (seen : Std.HashSet UInt64) : Std.HashSet UInt64 :=
  if seen.contains t.digest then seen else
  let seen := seen.insert t.digest
  match t with
  | .ctor _ _ args | .app _ _ args => args.foldl (fun seen a => strictPartsOf a seen) seen
  | .match _ x _ | .ite x _ _ | .un _ _ _ x => strictPartsOf x seen
  | .bin _ _ _ a b => strictPartsOf b (strictPartsOf a seen)
  | _ => seen

@[never_extract] unsafe def reachesStrictlyImpl (p t : Term) : Bool :=
  (unsafeBaseIO (remembered (·.strict) p.digest fun _ => strictPartsOf p {})).contains t.digest

-- whether a strict evaluation of `p` reaches `t`: asked of every known-defined term, over and over
@[implemented_by reachesStrictlyImpl]
opaque reachesStrictly (p t : Term) : Bool

@[never_extract] unsafe def noVarsImpl (t : Term) : Bool :=
  match t with
  | .var .. => false
  | .int .. | .bool _ | .stop _ | .field .. => true
  | _ => unsafeBaseIO (remembered (·.varless) t.digest fun _ => match t with
    | .ctor _ _ args | .app _ _ args => args.all noVarsImpl
    | .match _ x arms => noVarsImpl x && arms.all noVarsImpl
    | .ite c a b => noVarsImpl c && noVarsImpl a && noVarsImpl b
    | .un _ _ _ a => noVarsImpl a
    | .bin _ _ _ a b => noVarsImpl a && noVarsImpl b
    | _ => true)

@[never_extract] unsafe def valueOfImpl (P : Program) (fuel : Nat) (t : Term) : Option Value :=
  unsafeBaseIO (remembered (·.values) (mixHash t.digest (hash fuel)) fun _ => evalClosed P fuel t)

-- what a closed term evaluates to, evaluated once
@[implemented_by valueOfImpl]
opaque valueOf (P : Program) (fuel : Nat) (t : Term) : Option Value

-- whether a term reads no variable
@[implemented_by noVarsImpl]
opaque noVars (t : Term) : Bool

-- one level of it, the levels below read through `need`
def fieldNeedStep (need : Term → Nat) : Term → Nat
  | .var .. | .int .. | .bool _ | .stop _ => 0
  | .field depth _ _ => depth + 1
  | .ctor _ _ args | .app _ _ args => args.foldl (fun m a => max m (need a)) 0
  | .match _ x arms => max (need x) (arms.foldl (fun m a => max m (need a)) 0 - 1)
  | .ite c a b => max (need c) (max (need a) (need b))
  | .un _ _ _ a => need a
  | .bin _ _ _ a b => max (need a) (need b)

@[never_extract] unsafe def fieldNeedImpl (t : Term) : Nat :=
  if t.isLeaf then fieldNeedStep fieldNeedImpl t else
  unsafeBaseIO (remembered (·.needs) t.digest fun _ => fieldNeedStep fieldNeedImpl t)

-- how many binders a term needs around it for every field it reads to be bound: `t.scoped d` holds
-- exactly where this is at most `d`
@[implemented_by fieldNeedImpl]
opaque fieldNeed (t : Term) : Nat

-- `t.scoped 0`, read off `fieldNeed`: a term every field of which a binder inside it binds
def _root_.EchoKernel.Term.closedFields (t : Term) : Bool := fieldNeed t == 0

structure Kit where
  P : Program
  rules : List Rule := []
  -- terms known to be defined, with the derivation that shows it
  known : List (Term × Deriv) := []
  hole : Nat := 1000000
  -- how deep a closed term is evaluated: a hash of two blocks calls eighty rounds deep twice over
  fuel : Nat := 100000
  -- the sequent's variables, and the hypotheses that are truths, for the bit-vector fallback
  vars : List (Nat × Ty) := []
  truths : List (Nat × Term) := []
  -- every truth learned, as it normalized, with the derivation that shows it
  facts : List (Term × Deriv) := []
  -- an LRAT certificate that a formula is unsatisfiable, from wherever the builder gets one
  -- asked with what each variable standing for a term is a hash of, one question's told from another's by it
  oracle : List (Nat × UInt64) → Std.Tactic.BVDecide.BVLogicalExpr → Option String := fun _ _ => none
  -- a function shown total, and the index of the lemma `f(params) == f(params)` that says so
  totals : List (Nat × Nat) := []
  -- the same lemma with premises, an induction hypothesis: the function, its index and the lemma
  guarded : List (Nat × Nat × Sequent) := []
  -- how deep normalizing may nest: a rule that grows its own left side stops here
  budget : Nat := 64
  -- how deep an operation's guard may be proven inside another's: a fact can hold the operation
  -- whose guard is being proven, and without a bound each asks the other for ever
  guards : Nat := 8
  -- unfold a call even where its body is stuck, so bit-blasting sees through it
  eager : Bool := false
  -- functions a theory speaks of by name: unfolded only where their body gets somewhere, or the
  -- facts about them would find no call to read
  folded : List Nat := []
  -- functions the sequence theory speaks of: read through its facts, never past a decided test
  theory : List Nat := []
  -- whether a truth may be shown by bit-blasting, where normalizing and the linear rule fall short
  bits : Bool := true
  -- what each hypothesis added, so one can be set aside
  learned : List Learned := []
  -- the arguments of the call being unfolded, already normal
  normal : List Term := []
  -- what has been shown defined in this kit's sequent: none for a kit that keeps nothing
  memo : Option DefinedMemo := none
  -- functions never unfolded, where the calls a proven law of each is read at are looked for
  heldFns : List Nat := []
  -- calls never unfolded, a proven law having been read at each
  held : List Term := []
  -- the theory's facts read as rewrites while normalizing: the function, the lemma's index, the lemma
  rewrites : List (Nat × Nat × Sequent) := []
  -- the function each loop was read as
  loops : List Nat := []
  -- what the kit learned, as a hash of each thing it learned and set aside, in order: two kits that
  -- learned the same things the same way agree, and reading it costs nothing
  knowledge : UInt64 := 7

-- what a kit knows and how far it may go, as far as an answer it could not give depends on it
def Kit.state (K : Kit) : UInt64 :=
  [K.rules.length, K.known.length, K.facts.length, K.budget, K.guards, K.normal.length, if K.eager then 1 else 0,
    if K.bits then 1 else 0, K.guarded.length, K.totals.length].foldl (fun h n => mixHash h (hash n)) 7

-- the same, read off what the kit learned rather than how much: two kits of one sequent that learned
-- different things at the same lengths are told apart. what a call reduces to is read off this
def Kit.reductionState (K : Kit) : UInt64 :=
  let h := K.normal.foldl (fun h t => mixHash h t.digest) K.knowledge
  let h := K.held.foldl (fun h t => mixHash h t.digest) h
  [K.budget, K.guards, if K.eager then 1 else 0, if K.bits then 1 else 0, K.guarded.length, K.totals.length,
    K.heldFns.length, K.folded.length, K.rewrites.length, K.loops.length, K.fuel, K.hole].foldl
    (fun h n => mixHash h (hash n)) h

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
-- `tb` is `template` with `b` at `z`, which the caller built already: substituting again walks the term
def congr (z : Nat) (template tb : Term) (dab : Deriv) : Deriv :=
  .rewrite z (.same template tb) dab (.refl tb)

def chain : Deriv → Option Deriv → Deriv
  | d, none => d
  | d, some e => .trans d e

-- the children a strict evaluation reaches first, with a way to put one back
def children (eager : Bool) : Term → List Term
  | .ctor _ _ args | .app _ _ args => args
  | .match _ s _ => [s]
  -- a branch not yet taken is normalized only when unfolding eagerly
  -- `c && a` reads its right side too: a predicate's last test is often a call it makes
  | .ite c a b => if eager then [c, a, b] else if b matches .bool false then [c, a] else [c]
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

-- the integer subterms bit-blasting cannot read, outermost: a call, a match, a field, an integer `if`,
-- and a truth a call or a field answers
partial def bvAtomsOf : Term → List Term
  | .var .. | .int .. | .bool _ => []
  | .un _ _ _ a => bvAtomsOf a
  | .bin _ _ _ a b => bvAtomsOf a ++ bvAtomsOf b
  | t@(.ite c a b) =>
    if tyOf a == .bool then bvAtomsOf c ++ bvAtomsOf a ++ bvAtomsOf b
    else match tyOf t with
      | .int w _ => if w ≤ 64 && t.closedFields then [t] else []
      | _ => []
  | t =>
    match tyOf t with
    | .int w _ => if w ≤ 64 && t.closedFields then [t] else []
    | .bool => if (t matches .app .. || t matches .field ..) && t.closedFields then [t] else []
    | _ => []

-- the integer subterms a linear reading cannot take apart, outermost
partial def linAtomsOf : Term → List Term
  | .var .. | .int .. | .bool _ => []
  | .un .not _ _ a => linAtomsOf a
  | t@(.un .neg (.int ..) _ a) => if tyOf t matches .int .. then linAtomsOf a else []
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
  -- an unsigned value widened reads as the value, which is the atom
  | t@(.un .cast (.int v false) (.int w false) a) =>
    if w ≤ v then (if a matches .var .. then [] else atom a) else atom t
  -- a signed value widened, or reinterpreted at its own width, reads as what it means
  | t@(.un .cast (.int v _) (.int w true) a) =>
    if w < v then (if a matches .var .. then [] else atom a)
    else if w == v then linAtomsOf a
    else atom t
  | t@(.un .cast (.int v true) (.int w false) a) =>
    if w < v then (if a matches .var .. then [] else atom a)
    else if w == v then linAtomsOf a
    else atom t
  | t => atom t
where
  atom (t : Term) : List Term :=
    match tyOf t with
    | .int w s => if w ≤ 64 && (!s || 0 < w) && t.closedFields then [t] else []
    | _ => []

-- what an atom divides, when it is an unsigned division or remainder by a literal that is not 0, or
-- a signed one by a positive literal: the dividend, the sort and the literal, once each
def divisionsOf (atoms : List Term) : List (Term × Ty × Nat) :=
  atoms.foldl (fun acc t =>
    let found : Option (Term × Ty × Nat) := match t with
      | .bin .div ty@(.int w false) aty a (.int lty c) | .bin .rem ty@(.int w false) aty a (.int lty c) =>
        if aty == ty && lty == ty && c % 2 ^ w != 0 then some (a, ty, c) else none
      | .bin .div ty@(.int w true) aty a (.int lty c) | .bin .rem ty@(.int w true) aty a (.int lty c) =>
        if aty == ty && lty == ty && positiveLit w c then some (a, ty, c) else none
      | _ => none
    match found with
    | some (a, ty, c) => if acc.any (fun (b, ty', c') => b.sameAs a && ty' == ty && c' == c) then acc else acc ++ [(a, ty, c)]
    | none => acc) []

-- what an atom shifts, when it is a signed `>>` by a literal count below the sign bit: the operand,
-- the sort and the count, once each
def signedShiftsOf (atoms : List Term) : List (Term × Ty × Nat) :=
  atoms.foldl (fun acc t =>
    match t with
    | .bin .shr ty@(.int w true) aty a (.int lty k) =>
      if aty == ty && lty == ty && k + 1 < w && !acc.any (fun (b, ty', k') => b.sameAs a && ty' == ty && k' == k)
      then acc ++ [(a, ty, k)] else acc
    | _ => acc) []

-- a term whose circuit has no product, quotient or shift: cheap to bit-blast on its own
partial def cheapCircuit : Term → Bool
  | .bin op _ _ a b => !(op == .mul || op == .div || op == .rem || op == .shl || op == .shr) &&
    cheapCircuit a && cheapCircuit b
  | .un _ _ _ a => cheapCircuit a
  | .ite c a b => cheapCircuit c && cheapCircuit a && cheapCircuit b
  | .var .. | .int .. | .bool _ => true
  | _ => false

-- the dividends of every signed division or remainder by a positive literal, with their sort
partial def signedDividends : Term → List (Term × Ty)
  | .bin op ty aty a b =>
    let here := match op, ty, b with
      | .div, .int w true, .int _ c | .rem, .int w true, .int _ c =>
        if aty == ty && positiveLit w c && a.closedFields then [(a, ty)] else []
      | _, _, _ => []
    here ++ signedDividends a ++ signedDividends b
  | .un _ _ _ a => signedDividends a
  | .ite c a b => signedDividends c ++ signedDividends a ++ signedDividends b
  | .app _ _ args | .ctor _ _ args => args.flatMap signedDividends
  | .match _ s arms => signedDividends s ++ arms.flatMap signedDividends
  | _ => []

-- each atom replaced by its variable, wherever `bvAtomsOf` found it
partial def abstractAtoms (atoms : List (Term × Nat)) (t : Term) : Term :=
  match atoms.find? (·.1.sameAs t) with
  | some (_, z) => .var z (tyOf t)
  | none =>
    match t with
    | .un op ty aty a => .un op ty aty (abstractAtoms atoms a)
    | .bin op ty aty a b => .bin op ty aty (abstractAtoms atoms a) (abstractAtoms atoms b)
    | .ite c a b => .ite (abstractAtoms atoms c) (abstractAtoms atoms a) (abstractAtoms atoms b)
    | t => t

def dedupTerms (ts : List Term) : List Term :=
  ts.foldl (fun acc t => if acc.any (·.sameAs t) then acc else acc ++ [t]) []

-- `pat` read as `t`, binding the variables in `free` as it goes and reading every other one through `σ`
mutual
  partial def matchPat (free : List Nat) (σ : List (Nat × Term)) (pat t : Term) : Option (List (Nat × Term)) :=
    match pat, t with
    | .var i _, _ =>
      if !free.contains i then (if (pat.subst (fun j => σ.lookup j)).sameAs t then some σ else none) else
      match σ.lookup i with
      | some u => if u.sameAs t then some σ else none
      | none => some (σ ++ [(i, t)])
    | .app f _ args, .app g _ targs => if f == g then matchPats free σ args targs else none
    | .ctor d c args, .ctor d' c' targs => if d == d' && c == c' then matchPats free σ args targs else none
    | .bin op ty aty a b, .bin op' ty' aty' a' b' =>
      if op == op' && ty == ty' && aty == aty' then matchPats free σ [a, b] [a', b'] else none
    | _, _ => if (pat.subst (fun j => σ.lookup j)).sameAs t then some σ else none

  partial def matchPats (free : List Nat) (σ : List (Nat × Term)) : List Term → List Term → Option (List (Nat × Term))
    | [], [] => some σ
    | p :: ps, t :: ts => matchPat free σ p t >>= fun σ => matchPats free σ ps ts
    | _, _ => none
end

-- every call of `fns` in a term, outermost first, each once: a subterm met again is not walked again, so
-- a term shared a million times over, as a hash's rounds are once unfolded, costs what its distinct
-- subterms do. by stored hash, as the builder's memos are: a collision only misses a call
partial def appsOf (fns : List Nat) (t : Term) : List Term :=
  (walk t ({}, #[])).2.toList
where
  walk (t : Term) (st : Std.HashSet UInt64 × Array Term) : Std.HashSet UInt64 × Array Term :=
    if st.1.contains t.digest then st else
    let st := (st.1.insert t.digest, st.2)
    match t with
    | .app f _ args => args.foldl (fun acc a => walk a acc) (if fns.contains f then (st.1, st.2.push t) else st)
    | .ctor _ _ args => args.foldl (fun acc a => walk a acc) st
    | .match _ x arms => arms.foldl (fun acc a => walk a acc) (walk x st)
    | .ite c a b => walk b (walk a (walk c st))
    | .un _ _ _ a => walk a st
    | .bin _ _ _ a b => walk b (walk a st)
    | _ => st

def goalTerm : Atom → Term
  | .same p _ => p
  | .defined t => t

-- what a lemma's own variables are at a call of its function: the call its claim makes, read as this one,
-- or the call's arguments in order where the claim makes none, a variable past them left for the caller
-- to bind. a law that fixes an argument, `f(s, true)`, has fewer variables than `f` has parameters
def callBindings (L : Sequent) (call : Term) : List (List (Nat × Term)) :=
  let names := namesOf L.vars
  match call with
  | .app fn _ args =>
    match appsOf [fn] (goalTerm L.goal) with
    | [] => [names.zip args]
    | pats => pats.filterMap fun pat => matchPat names [] pat call
  | _ => []

-- the operand positions a strict evaluation of `t` takes to reach `target`
partial def strictPath (target t : Term) : Option (List Nat) :=
  (walk t {}).1
where
  -- a subterm the target was not found in is not searched again
  walk (t : Term) (seen : Std.HashSet UInt64) : Option (List Nat) × Std.HashSet UInt64 :=
    if t.sameAs target then (some [], seen) else
    if seen.contains t.digest then (none, seen) else
    let step := (List.range 16).foldl (fun (acc : Option (List Nat) × Std.HashSet UInt64) i =>
      match acc.1 with
      | some _ => acc
      | none => match t.strictArg i with
        | some s => let (found, seen) := walk s acc.2; (found.map (i :: ·), seen)
        | none => acc) (none, seen)
    match step.1 with
    | some _ => step
    | none => (none, step.2.insert t.digest)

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
  s.sameAs t || match t with
    | .ctor _ _ args | .app _ _ args => args.any s.occursIn
    | .match _ x arms => s.occursIn x || arms.any s.occursIn
    | .ite c a b => s.occursIn c || s.occursIn a || s.occursIn b
    | .un _ _ _ a => s.occursIn a
    | .bin _ _ _ a b => s.occursIn a || s.occursIn b
    | _ => false

-- an `if` whose test a rule's own `if` has: its branches are read too, so the two can meet
def Kit.alignsWith (K : Kit) : Term → Bool
  | .ite c _ _ => !(c matches .bool _) && K.rules.any fun r => match r.lhs with
    | .ite c' _ _ => c'.sameAs c
    | _ => false
  | _ => false

-- a truth bit-blasting cannot read even with its atoms taken apart: a comparison of sequences, or a
-- predicate a function answers
def opaqueTruth (P : Program) : Term → Bool
  | .bin .eq .bool (.data d) _ _ => !payloadFree P d
  | .app _ .bool _ => true
  | .un .not .bool .bool p => opaqueTruth P p
  | _ => false

def Kit.learnOne (K : Kit) (p : Term) (d : Deriv) : Kit :=
  let K := { K with
    normal := []
    known := (p, .definedOfSame d (.leaf (.bool true))) :: K.known
    facts := K.facts ++ [(p, d)]
    knowledge := mixHash K.knowledge p.digest }
  match p with
  | .bin .eq _ ty a b =>
    let dp := Deriv.definedOfSame d (.leaf (.bool true))
    -- two truths equal: toward the one bit-blasting reads, so the other is never what it is left with
    -- or a sequence a call computes, toward the variable holding it: what is known of the variable
    -- stays known, and the call unfolded one step reads as the variable again
    let towardA := (ty == .bool && opaqueTruth K.P b && !opaqueTruth K.P a) ||
      (ty matches .data _ && a matches .var .. && b matches .app ..)
    -- toward the side the other holds: the other way rewrites without end
    let rule : Option Rule := if a.sameAs b then none
      else if a.occursIn b || (towardA && !b.occursIn a) then some ⟨b, a, .symm (.eqTrue d)⟩
      else some ⟨a, b, .eqTrue d⟩
    -- a left side another rule already rewrites: its two right sides are one, toward a variable
    let joined : List Rule := match rule with
      | some r => match K.rules.find? (fun q => q.lhs.sameAs r.lhs && !q.rhs.sameAs r.rhs) with
        | some q =>
          let same := Deriv.trans (.symm r.proof) q.proof
          if r.rhs matches .var .. then [⟨q.rhs, r.rhs, .symm same⟩]
          else if q.rhs matches .var .. then [⟨r.rhs, q.rhs, same⟩]
          else []
        | none => []
      | none => []
    { K with
      rules := K.rules ++ rule.toList ++ joined
      known := (a, .strict dp 0) :: (b, .strict dp 1) :: K.known }
  | _ => { K with rules := K.rules ++ [⟨p, .bool true, d⟩] }


-- a fact's claim as a rewrite: an equation's two sides, or a truth and `true`
def rewriteSides : Atom → Option (Term × Term)
  | .same (.bin .eq .bool _ lhs rhs) (.bool true) => some (lhs, rhs)
  | .same p@(.app ..) (.bool true) => some (p, .bool true)
  | _ => none

-- how many calls of these functions a term makes
partial def callsOf (fns : List Nat) : Term → Nat
  | .app f _ args => (if fns.contains f then 1 else 0) + (args.map (callsOf fns)).sum
  | .ctor _ _ args => (args.map (callsOf fns)).sum
  | .match _ s arms => callsOf fns s + (arms.map (callsOf fns)).sum
  | .ite c a b => callsOf fns c + callsOf fns a + callsOf fns b
  | .un _ _ _ a => callsOf fns a
  | .bin _ _ _ a b => callsOf fns a + callsOf fns b
  | _ => 0

-- does a claim say what a call of `fn` answers: more than that it has a value, and not how two of them relate
def _root_.EchoKernel.Sequent.answers (L : Sequent) (fn : Nat) : Bool :=
  match L.goal with
  | .same p _ =>
    let calls := appsOf [fn] p
    let several := match calls with
      | c :: cs => cs.any (!·.sameAs c)
      | [] => false
    !several && !(match rewriteSides L.goal with
      | some (a, b) => a.sameAs b
      | none => false)
  | _ => false

-- the theory's lemmas whose left side is a call naming every variable and whose right side makes fewer
def theoryRewrites (theory : List Nat) (guarded : List (Nat × Nat × Sequent)) : List (Nat × Nat × Sequent) :=
  guarded.filterMap fun (_, k, L) => do
    let (lhs, rhs) ← rewriteSides L.goal
    let f ← match lhs with
      | .app f _ _ => if theory.contains f then some f else none
      | _ => none
    if lhs.sameAs rhs then none
    if !(L.vars.all fun (i, _) => lhs.varsIn (· != i) == false) then none
    if callsOf theory rhs ≥ callsOf theory lhs then none
    some (f, k, L)

mutual
  partial def Kit.defined? (K : Kit) (t : Term) : Option Deriv :=
    if t.isLeaf then K.definedDirectly t else
    memoDefined K.memo t K.state fun _ => if !spend t then none else K.definedDirectly t <|> K.definedInFact t

  -- a term a known-defined one evaluates on its way: a field of a call a fact reads
  partial def Kit.definedInFact (K : Kit) (t : Term) : Option Deriv :=
    if t.isLeaf then none else
    K.known.findSome? fun (p, d) =>
      if p.sameAs t || !reachesStrictly p t then none else
      (strictPath t p).map fun path => path.foldl (fun d i => Deriv.strict d i) d

  partial def Kit.definedDirectly (K : Kit) (t : Term) : Option Deriv :=
    match K.known.find? (·.1.sameAs t) with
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
          -- a guard's proof asks its atoms defined, and a fact may hold this very term as one: each
          -- level spends, or the two ask each other without end
          if !gs.isEmpty && K.guards == 0 then none
          let K' := { K with guards := K.guards - 1 }
          let hs ← gs.mapM K'.prove
          some (.opDefined t ds hs)
        | .ite c a b => do
          let dc ← K.defined? c
          let da ← K.defined? a
          let db ← K.defined? b
          some (.iteDefined c a b dc da db)
        | .app fn ty args =>
          -- a function the program leaves open answers wherever its arguments have values
          if ((K.P.functions[fn]?).map (·.body.isNone)).getD false then do
            let ds ← args.mapM K.defined?
            some (.opaqueDefined fn ty args ds)
          else
          match K.totals.lookup fn with
          | some k => do
            let ds ← args.mapM K.defined?
            some (.strict (.definedOfSame (.lemma k args ds []) (.leaf (.bool true))) 0)
          | none =>
            -- a lemma or an induction hypothesis about it, where its premises hold at these arguments.
            -- a premise may need the same call defined again, so each level spends from a small budget
            -- its variables are the call's arguments in order where there are as many, else what its own
            -- call binds them to: a law that fixes an argument has fewer
            let viaHypothesis : Option Deriv := (K.guarded.filter (·.1 == fn)).findSome? fun (_, k, L) =>
              let names := namesOf L.vars
              let bindings := if names.length == args.length then [names.zip args] else callBindings L t
              bindings.findSome? fun bound => do
              if K.budget == 0 then none
              let args ← (namesOf L.vars).mapM (List.lookup · bound)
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
            if !(arms.all (·.closedFields)) || (K.P.datatypes[D]?).map (·.ctors.length) != some arms.length then none
            let ds ← K.defined? s
            let das ← arms.mapM K.defined?
            some (.matchDefined ty s arms ds das)
          viaArms <|> K.definedByValue t
        | _ => K.definedByValue t

  -- a closed term by computing it, any other by what it normalizes to
  partial def Kit.definedByValue (K : Kit) (t : Term) : Option Deriv :=
    if noVars t && t.closedFields then
      match valueOf K.P K.fuel t with
      | some _ => some (.computeDefined t K.fuel)
      | none => K.definedByNorm t
    else K.definedByNorm t

  -- defined because what it normalizes to is
  partial def Kit.definedByNorm (K : Kit) (t : Term) : Option Deriv :=
    if K.budget == 0 then none else
    -- shallow: a normal form's calls are tried again on every level, so a deep one repeats the work below it
    let K := { K with budget := min (K.budget - 1) 16 }
    -- a call of a function that does not call itself, its tests stuck: its body unfolded, each
    -- branch defined where its test is
    let unfolded : Unit → Option Deriv := fun _ => match t with
      | .app fn _ _ =>
        if !((K.P.functions[fn]?.bind (·.body)).map (!·.mentions fn)).getD false then none else
        match { K with eager := true, folded := [] }.norm t with
        | (t', some d) => if t'.sameAs t then none else (K.defined? t').map (.definedOfSame d)
        | (_, none) => none
      | _ => none
    match K.norm t with
    | (t', some d) => if t'.sameAs t then unfolded () else (K.defined? t').map (.definedOfSame d)
    | (_, none) => unfolded ()

  -- truth of a boolean term: normalize it to `true`, or to `x == x` with x known to be defined
  partial def Kit.prove (K : Kit) (t : Term) : Option Deriv :=
    let (t', d) := K.norm t
    let d := d.getD (.refl t)
    match t' with
    | .bool true => some d
    | .bin .eq ty aty x y =>
      if x.sameAs y then
        match K.defined? x with
        | some dx => some (.trans d (.eqRefl ty aty dx))
        | none => ((K.linProveAtoms t') <|> (K.bitBlast t')).map (.trans d)
      else
        match K.ringProve ty aty x y with
        | some r => some (.trans d r)
        | none =>
          -- two sequences built differently far enough down: every call on both sides unfolded
          let eagerly : Unit → Option Deriv := fun _ =>
            if K.eager || !(aty matches .data _) then none else { K with eager := true }.prove t'
          ((K.congrProve ty aty x y) <|> (K.linProveAtoms t') <|> (K.bitBlast t') <|> eagerly ()).map (.trans d)
    -- a remainder below its positive divisor, without bit-blasting a division
    | .bin .lt .bool aty (.bin .rem ty aty' a b) b' =>
      let r := Term.bin .rem ty aty' a b
      let viaRule : Option Deriv := do
        if !(b.sameAs b' && ty == aty && aty' == aty) then none
        let dd ← K.defined? r
        let dp ← K.prove (.bin .lt .bool aty (.int aty 0) b)
        some (.trans d (.remBelow r dd dp))
      match viaRule with
      | some p => some p
      | none => ((K.linProveAtoms t') <|> (K.bitBlast t')).map (.trans d)
    -- `c && a` side by side, `a` with `c` known: it may only have a value where `c` holds
    | .ite c a (.bool false) =>
      let bySides : Option Deriv := do
        let dc ← K.prove c
        -- learned as a hypothesis is, so an equation rewrites its side rather than only itself
        let da ← (K.learnOne c dc).prove a
        some (.trans d (.trans (.iteTrue c a (.bool false) dc) da))
      bySides <|> ((K.linProveAtoms t') <|> (K.bitBlast t')).map (.trans d)
    | _ => ((K.linProveAtoms t') <|> (K.bitBlast t') <|> K.linProveCasts t').map (.trans d)

  -- a narrowing cast the goal compares read as a remainder, only where nothing else showed the goal
  partial def Kit.linProveCasts (K : Kit) (t : Term) : Option Deriv :=
    let own := dedupTerms (linAtomsOf t)
    if !own.any (fun a => shiftFact a matches some _ && a matches .un .cast ..) then none
    else K.linProveOver t own (casts := true)

  -- bit-blasting, where the kit allows it
  partial def Kit.bitBlast (K : Kit) (t : Term) : Option Deriv :=
    if K.bits then K.bvProve t <|> K.bvProveAtoms t else none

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
      if a.sameAs b then return acc
      let dab ← K.prove (.bin .eq .bool (tyOf a) a b)
      let step := congr z (rebuild (cur.set k (.var z (tyOf a)))) (rebuild (cur.set k b)) (.eqTrue dab)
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
    -- a goal built of comparisons and sums alone, a division's guard by a literal divisor say, is
    -- first asked on its own: when it holds without the facts its certificate is a few clauses
    let alone : Option String := if cheapCircuit t then K.oracle [] (bvQuery K.P K.vars [] G) else none
    let usable := if alone.isSome then [] else K.truths.filterMap fun (i, p) => (bvForm K.P Γ p).map (i, ·)
    let cert ← alone <|> K.oracle [] (bvQuery K.P K.vars (usable.map (·.2)) G)
    let dd ← K.defined? t
    some (.bvDecide (usable.map (·.1)) t dd cert)

  -- the same with every defined closed integer subterm it cannot read taken as a fresh variable:
  -- the goal's own first, so the facts about other atoms do not grow the problem, then every one. a
  -- truth only where the goal reads it: every sequence's `fits` would join every problem otherwise
  partial def Kit.bvProveAtoms (K : Kit) (t : Term) : Option Deriv :=
    let own := dedupTerms (bvAtomsOf t)
    let all := dedupTerms (own ++ K.facts.flatMap (fun (p, _) => (bvAtomsOf p).filter (tyOf · != .bool)))
    K.bvProveOver t own <|> (if all.length == own.length then none else K.bvProveOver t all)

  -- the same atoms, the goal shown by linear arithmetic over integers: a certificate of a few numbers
  -- where bit-blasting an adder writes megabytes
  partial def Kit.linProveAtoms (K : Kit) (t : Term) : Option Deriv :=
    let own := dedupTerms (linAtomsOf t)
    let all := dedupTerms (own ++ K.facts.flatMap (fun (p, _) => linAtomsOf p))
    K.linProveOver t own <|> (if all.length == own.length then none else K.linProveOver t all)

  partial def Kit.linProveOver (K : Kit) (t : Term) (found : List Term) (casts : Bool := false) : Option Deriv := do
    -- shifts and masks by a literal, and with `casts` the goal's narrowing casts, read a few readings deep
    let (found, shifted) := Id.run do
      let mut found := found
      let mut read : List Term := []
      let mut shifted : List (Deriv × Term) := []
      for _ in [0:(if casts then 3 else 1)] do
        let fresh := found.filter fun a => !read.any (·.sameAs a)
        if fresh.isEmpty then break
        read := read ++ fresh
        let more : List (Deriv × Term) := fresh.filterMap fun a =>
          if !(casts && a.occursIn t) && a matches .un .cast .. then none else match shiftFact a with
          | some (x, _, fact) => (K.defined? x).map fun dx => (Deriv.shiftAs a dx, fact)
          | none => none
        shifted := shifted ++ more
        found := dedupTerms (found ++ more.flatMap fun (_, fact) => match fact with
          | .bin .eq _ _ _ rhs => linAtomsOf rhs
          | _ => [])
        -- a division or remainder by a literal comes with both of its parts and what relates them to the
        -- dividend, whose own atoms are then atoms too
        found := dedupTerms (found ++ (divisionsOf found).flatMap fun (a, ty, c) =>
          [Term.bin .div ty ty a (.int ty c), Term.bin .rem ty ty a (.int ty c)] ++ linAtomsOf a)
        -- a signed shift by a literal is the floor of a division, whose operand's atoms are atoms too
        found := dedupTerms (found ++ (signedShiftsOf found).flatMap fun (a, _, _) => linAtomsOf a)
      return (found, shifted)
    let divisions := divisionsOf found
    let divided : List (Deriv × Term) := divisions.flatMap fun (a, ty, c) =>
      match K.defined? a with
      | some da =>
        if ty.signed then
          -- the value bounds both parts; the sign, where the facts show one, relates them to `a`
          let byValue := (sdivFacts a ty c .value).zipIdx.map fun (f, k) => (Deriv.sdivParts a ty c da k, f)
          let zero := Term.int ty 0
          let bySign : List (Deriv × Term) :=
            match K.signOf a ty zero with
            | some (known, ds) => (sdivFacts a ty c known).zipIdx.map fun (f, k) => (Deriv.sdivParts a ty c ds k, f)
            | none => []
          byValue ++ bySign
        else (divFacts a ty c).zipIdx.map fun (f, k) => (Deriv.divParts a ty c da k, f)
      | none => []
    let shiftedRight : List (Deriv × Term) := (signedShiftsOf found).flatMap fun (a, ty, k) =>
      match K.defined? a with
      | some da => (sshrFacts a ty k).zipIdx.map fun (f, j) => (Deriv.sshrParts a ty k da j, f)
      | none => []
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
    let facts : List (Deriv × Term) := K.facts.map (fun (p, d) => (d, p)) ++ shifted ++ divided ++ shiftedRight
    let usable := facts.filterMap fun (d, p) =>
      let q := abstractAtoms table p
      if q matches .bool false then some (d, q) else (linCmp Γ xs q).map fun _ => (d, q)
    let cert ← linCertFor Γ xs (usable.map (·.2)) goal
    let dd ← K.defined? t
    some (.linAtoms (usable.map (·.1)) zs (defined.map (·.1)) (defined.map (·.2)) (usable.map (·.2)) goal dd cert)

  -- the sign of a signed dividend, where the facts show it without dividing: at least zero, or below
  partial def Kit.signOf (K : Kit) (a : Term) (ty : Ty) (zero : Term) : Option (DivKnown × Deriv) :=
    let nonneg := Term.bin .le .bool ty zero a
    let neg := Term.bin .lt .bool ty a zero
    let plain := { K with bits := false }
    match plain.linProveOver nonneg (dedupTerms (linAtomsOf nonneg)) with
    | some d => some (.nonneg, d)
    | none => (plain.linProveOver neg (dedupTerms (linAtomsOf neg))).map fun d => (.neg, d)

  -- a signed division by a literal in `t` whose dividend's sign the facts do not show
  partial def Kit.openSign (K : Kit) (t : Term) : Bool :=
    (signedDividends t).any fun (a, ty) => (K.signOf a ty (.int ty 0)).isNone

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
    let cert ← K.oracle (zs.zip (defined.map (·.1.digest))) (bvQuery K.P vars (usable.map (·.2.2)) G)
    let dd ← K.defined? t
    some (.bvAtoms (usable.map (·.1)) zs (defined.map (·.1)) (defined.map (·.2)) (usable.map (·.2.1))
      (abstractAtoms table t) dd cert)

  -- t' and a derivation of `same t t'`
  partial def Kit.norm (K : Kit) (t : Term) : Term × Option Deriv :=
    if K.normal.any (·.sameAs t) then (t, none) else
    if K.budget == 0 || !spend t then (t, none) else
    -- a record read field by field holds what built it once per field: read once, or its cost is a
    -- power of how many calls made it
    if t matches .match .. then memoNorm K.memo t K.reductionState fun _ => K.normHere t else K.normHere t

  partial def Kit.normHere (K : Kit) (t : Term) : Term × Option Deriv :=
    let K := { K with budget := K.budget - 1 }
    let (t1, d1) := K.normChildren t 0 t none
    match K.step t1 with
    | some (t2, d2) =>
      let (t3, d3) := K.norm t2
      (t3, some (chainOpt (chainOpt d1 d2) d3))
    | none => (t1, d1)

  partial def Kit.normChildren (K : Kit) (t : Term) (i : Nat) (acc : Term) (d : Option Deriv) :
      Term × Option Deriv :=
    match (children (K.eager || K.alignsWith acc) acc)[i]? with
    | none => (acc, d)
    | some c =>
      let (c', dc) := K.norm c
      match dc with
      | none => K.normChildren t (i + 1) acc d
      | some dc =>
        let template := withChild acc i (.var K.hole (tyOf c))
        let next := withChild acc i c'
        K.normChildren t (i + 1) next (some (chainOpt d (congr K.hole template next dc)))

  partial def Kit.step (K : Kit) (t : Term) : Option (Term × Deriv) :=
    match K.rules.find? (·.lhs.sameAs t) with
    | some r => some (r.rhs, r.proof)
    | none =>
      if noVars t && t.closedFields && !(t matches .bool _ | .int .. ) then
        match valueOf K.P K.fuel t >>= fun v => valueTerm K.P v (tyOf t) with
        | some vt => if vt.sameAs t then none else some (vt, .compute t vt K.fuel)
        -- a recursive call the evaluator could not finish is not finished by unfolding it by hand
        | none =>
          match t with
          | .app fn _ _ => if ((K.P.functions[fn]?.bind (·.body)).map (·.mentions fn)).getD false then none else K.reduce t
          | _ => K.reduce t
      else K.reduce t

  -- a theory call rewritten by a fact whose left side it matches, each premise shown without bit-blasting
  partial def Kit.rewrite (K : Kit) (t : Term) : Option (Term × Deriv) :=
    match t with
    | .app fn _ _ =>
      if K.guards == 0 || !K.rewrites.any (·.1 == fn) then none else
      -- what it could not rewrite is kept by what the kit knew, at any depth
      let known := [K.rules.length, K.known.length, K.facts.length, K.guards, K.guarded.length].foldl
        (fun h n => mixHash h (hash n)) 11
      memoRewrite K.memo t known fun _ =>
      let K' := { K with guards := K.guards - 1, bits := false }
      K.rewrites.findSome? fun (f, k, L) => do
        if f != fn then none
        let names := namesOf L.vars
        let (lhs, rhs) ← rewriteSides L.goal
        let σ ← matchPat names [] lhs t
        let args ← names.mapM (List.lookup · σ)
        if !spend t then none
        let ds ← args.mapM K.defined?
        let σ' := substOfList names args
        -- a fact about one call, `drop(s, 0)`, rewrites only where normalizing shows its premise. a
        -- folded `grow` is not counted: it stands at every push of a loop, and its facts' premises
        -- asked of the linear rule at each spent a constructor's obligation
        let shallow := callsOf (K.theory.filter (!K.folded.contains ·)) lhs ≤ 1
        let prems ← L.hyps.mapM fun h => match h.subst σ' with
          | .same p (.bool true) =>
            if !shallow then K'.prove p else
            match K'.norm p with
            | (.bool true, d) => some (d.getD (.refl p))
            | _ => none
          | _ => none
        let d := Deriv.lemma k args ds prems
        match L.goal with
        | .same (.bin .eq _ _ _ _) (.bool true) => some (rhs.subst σ', .eqTrue d)
        | _ => some (.bool true, d)
    | _ => none

  partial def Kit.reduce (K : Kit) (t : Term) : Option (Term × Deriv) :=
    match t with
    | .app fn ty args => memoReduce K.memo t K.reductionState fun _ => (K.rewrite t) <|> do
      let isHeld := K.heldFns.contains fn || K.held.any (·.sameAs t)
      let F ← K.P.functions[fn]?
      let body ← F.body
      if isHeld then K.heldBase fn ty args F body else
      if body.mentions fn && takesApartUnbuilt F body args then none
      let ds ← args.mapM K.defined?
      let unfolded := body.subst (substOfList (namesOf F.params) args)
      -- a recursive body is read as it stands: eagerly, its own calls would unfold without end
      let (res, dres) := { K with eager := K.eager && !body.mentions fn, normal := args }.norm unfolded
      -- unfold only where it gets somewhere
      -- eagerly only a function that does not call itself: a recursive one is for induction
      -- a recursive body gets somewhere only by deciding a test: `c && f(...)` with `c` stuck is the
      -- call again one level down, and unfolding it again would never end
      let recursive := body.mentions fn
      -- a field of a value nothing built is no place a body is stuck at: an accessor reads as that field
      let projection := match res with
        | .match _ _ [.field ..] => !recursive
        | _ => false
      let stuck := (headStuck res && !projection) || (recursive && !K.theory.contains fn && match res with
        | .ite c _ (.bool false) => !(c matches .bool _)
        | _ => false)
      -- a test the linear rule decides, its length being zero say: the body goes on past it
      -- a theory function handed a value a constructor built took it apart: its test is about that value
      let built := K.theory.contains fn && args.any (· matches .ctor ..)
      let onLength := !K.theory.contains fn && K.baseOnLength fn body
      -- normalizing may have decided it already, and stopped at the test after it
      let past := onLength && match unfolded with
        | .ite c _ _ => (({ K with eager := false, normal := args }.norm c).1 matches .bool _)
        | _ => false
      let decided := if stuck && recursive && past then some (res, dres)
        else if stuck && recursive && (onLength || built) then
          (K.decideTest res built).map fun (res', d') =>
          let (res'', d'') := K.norm res'
          (res'', some (chainOpt (some (chainOpt dres (some d'))) d''))
        else none
      match decided with
      | some (res, dres) => some (res, chainOpt (some (.unfold fn ty args ds)) dres)
      | none =>
      if stuck && !(K.eager && !recursive && !K.folded.contains fn) then none
      else some (res, chainOpt (some (.unfold fn ty args ds)) dres)
    | .match ty (.ctor d c args) arms => do
      let arm ← arms[c]?
      let ds ← args.mapM K.defined?
      some (arm.instField 0 args, .matchCtor ty d c args arms ds)
    | .ite (.bool true) a b => some (a, .iteTrue (.bool true) a b (.refl (.bool true)))
    -- a bound a model operation owes, its else no value: the value where the linear rule shows the bound
    | .ite c a e@(.stop _) => do
      if c matches .bool _ then none
      let d ← K.linProveAtoms c
      some (a, .iteTrue c a e d)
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
    -- steps by literals, one after the other: one step by their sum, or none
    | .bin op₂ ty@(.int w _) _ (.bin op₁ _ _ x (.int _ k)) (.int _ k') => do
      if !(op₁ == .add || op₁ == .sub) || !(op₂ == .add || op₂ == .sub) || op₁ == op₂ || k == 0 || k' == 0 ||
          !(tyOf x == ty) then none
      let signed := fun (op : Op) (n : Nat) => if op == .add then (n : Int) else -(n : Int)
      let total := (signed op₁ k + signed op₂ k') % (2 ^ w : Nat)
      let total := total.toNat
      let r : Term := if total == 0 then x
        else if total ≤ 2 ^ (w - 1) then .bin .add ty ty x (.int ty total)
        else .bin .sub ty ty x (.int ty (2 ^ w - total))
      let dt ← K.defined? t
      let dr ← K.defined? r
      match ringExpr (paramCtx K.vars) w t, ringExpr (paramCtx K.vars) w r with
      | some _, some _ => some (r, .ring w t r dt dr)
      | _, _ => (K.linProveAtoms (.bin .eq .bool ty t r)).map fun d => (r, .eqTrue d)
    -- zero divided by anything it is defined at
    | .bin op ty@(.int w _) _ (.int lty z) b => do
      if !(op == .div || op == .rem) || lty != ty || z % 2 ^ w != 0 || b matches .int .. then none
      let dt ← K.defined? t
      some (.int ty 0, .eqTrue (.zeroDiv t dt))
    -- a defined term is equal to itself
    | .bin .eq ty aty x y => do
      if !x.sameAs y then none
      let dx ← K.defined? x
      some (.bool true, .eqRefl ty aty dx)
    | _ => none

  -- a body whose first test is a parameter's length, or an integer parameter, against a literal: a
  -- function that walks a sequence or counts down, its base case. a loop, or a function a law is read
  -- for, is read through its lemma, where that says what a call answers
  partial def Kit.baseOnLength (K : Kit) (fn : Nat) (body : Term) : Bool :=
    -- a loop answers a record of how it ended, which a recursion with a lemma line of its own need not
    let loop := K.loops.contains fn && match K.P.functions[fn]? with
      | some F => (F.result matches .data _)
      | none => true
    -- that an answer fits says nothing of what it is
    let fitsAlone := fun (L : Sequent) => match L.goal with
      | .same (.app f _ [_]) (.bool true) => K.theory.contains f
      | _ => false
    let length := fun (t : Term) => match t with
      | .app f _ [.var ..] => K.theory.contains f
      | .var _ (.int ..) => !loop && !K.guarded.any fun (g, _, L) => g == fn && L.answers fn && !fitsAlone L
      | _ => false
    let test := fun (t : Term) => match t with
      | .bin _ .bool (.int ..) a (.int ..) => length a
      | .bin _ .bool (.int ..) (.int ..) b => length b
      | _ => false
    match body with
    | .ite (.un .not .bool .bool c) _ _ => test c
    | .ite c _ _ => test c
    | _ => false

  -- a held call at its base case is what that answers: nothing of the function is left in it to hold
  partial def Kit.heldBase (K : Kit) (fn : Nat) (ty : Ty) (args : List Term) (F : Function) (body : Term) :
      Option (Term × Deriv) := do
    if !(body.mentions fn && K.baseOnLength fn body) then none
    let ds ← args.mapM K.defined?
    let (res, dres) := { K with eager := false, normal := args }.norm (body.subst (substOfList (namesOf F.params) args))
    let unfold := Deriv.unfold fn ty args ds
    if !res.mentions fn then some (res, chainOpt (some unfold) dres) else
    let (res', d') ← K.decideTest res
    if res'.mentions fn then none else some (res', chainOpt (some unfold) (some (chainOpt dres (some d'))))

  -- an `if` on an integer comparison the linear rule decides, either way
  partial def Kit.decideTest (K : Kit) (t : Term) (anyTest : Bool := false) : Option (Term × Deriv) :=
    match t with
    | .ite c a b =>
      -- a base case: a comparison with a literal, as a length against 0 or 2
      let literal := fun (t : Term) => match t with
        | .bin op .bool (.int ..) a b => (op == .eq || op == .lt || op == .le) && (anyTest || a matches .int .. || b matches .int ..)
        | _ => false
      let isTest := match c with
        | .un .not .bool .bool t => literal t
        | t => literal t
      if !isTest then none else
      match K.linProveAtoms c with
      | some d => some (a, .iteTrue c a b d)
      | none => (K.linProveAtoms (.un .not .bool .bool c)).map fun d => (b, .iteFalse c a b d)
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
  -- a negation negated is what it negates, which the linear rule reads
  | .un .not .bool .bool (.un .not .bool .bool q) =>
    let dq := Deriv.strict (.strict (.definedOfSame d (.leaf (.bool true))) 0) 0
    K.learn q (.trans (.symm (.notNot q dq)) d)
  | _ => K

-- a side of a conjunction, normalized as a hypothesis is: inside an `if` whose condition is stuck the
-- branches were not
partial def Kit.learnSide (K : Kit) (p : Term) (d : Deriv) : Kit :=
  match K.norm p with
  | (p', some dn) => if p'.sameAs p then K.learn p d else K.learn p' (.trans (.symm dn) d)
  | (_, none) => K.learn p d
end

-- a hypothesis: `p == true` is learned and kept for the bit-vector fallback, `p == false` rewrites p
def Kit.hyp (K : Kit) (i : Nat) : Atom → Kit
  -- an equation also as it reads under what is known: a rule's left side has to be one normalizing meets
  | .same p@(.bin .eq _ _ _ _) (.bool true) =>
    let K' := K.learn p (.hyp i)
    let K' := match K.norm p with
      | (p', some dn) => if p'.sameAs p || p' matches .bool _ then K' else K'.learn p' (.trans (.symm dn) (.hyp i))
      | (_, none) => K'
    { K' with truths := K.truths ++ [(i, p)] }
  | .same p (.bool true) => { K.learn p (.hyp i) with truths := K.truths ++ [(i, p)] }
  | .same p (.bool false) =>
    -- and `!p` as a fact, which bit-blasting can read where the rule only rewrites
    let z := K.hole
    let negated := Deriv.rewrite z (Atom.truth (.un .not .bool .bool (.var z .bool))) (.hyp i)
      (.compute (.un .not .bool .bool (.bool false)) (.bool true) 10)
    { K with
      rules := K.rules ++ [⟨p, .bool false, .hyp i⟩]
      known := (p, .definedOfSame (.hyp i) (.leaf (.bool false))) :: K.known
      facts := K.facts ++ [(.un .not .bool .bool p, negated)]
      knowledge := mixHash (mixHash K.knowledge 1) p.digest }
  | .defined t => { K with known := (t, .hyp i) :: K.known, knowledge := mixHash (mixHash K.knowledge 2) t.digest }
  -- a named term: it reads as what its case put in its place
  | .same t u =>
    let known := match K.defined? u with
      | some du => (t, .definedOfSame (.hyp i) du) :: K.known
      | none => K.known
    { K with rules := K.rules ++ [⟨t, u, .hyp i⟩], known, knowledge := mixHash (mixHash K.knowledge t.digest) u.digest }

-- `after`, learned from `before` by learning hypothesis `i`, with a record of what that added
def Kit.recordLearned (before after : Kit) (i : Nat) (again : Bool := false) : Kit :=
  { after with learned := after.learned ++ [⟨i, (before.rules.length, after.rules.length),
      (before.facts.length, after.facts.length), (before.known.length, after.known.length), again⟩] }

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
    learned := K.learned.filter (·.hyp != i)
    knowledge := mixHash (mixHash K.knowledge 3) (hash i) }

-- the kit with what the records `gone` picks set aside for good, the others' positions moved to match
def Kit.dropLearned (K : Kit) (gone : Learned → Bool) : Kit :=
  let out := K.learned.filter gone
  if out.isEmpty then K else
  let n := K.known.length
  -- a position less what the spans set aside below it took
  let shift := fun (spans : List (Nat × Nat)) (p : Nat) =>
    p - spans.foldl (fun acc (lo, hi) => if hi ≤ p then acc + (hi - lo) else acc) 0
  let rs := out.map (·.rules)
  let fs := out.map (·.facts)
  let ks := out.map (·.known)
  { K with
    rules := outsideSpans rs id K.rules
    facts := outsideSpans fs id K.facts
    known := outsideSpans ks (fun j => n - 1 - j) K.known
    knowledge := out.foldl (fun h l => mixHash h (hash l.hyp)) (mixHash K.knowledge 4)
    learned := (K.learned.filter (!gone ·)).map fun l =>
      { l with
        rules := (shift rs l.rules.1, shift rs l.rules.1 + (l.rules.2 - l.rules.1))
        facts := (shift fs l.facts.1, shift fs l.facts.1 + (l.facts.2 - l.facts.1))
        known := (shift ks l.known.1, shift ks l.known.1 + (l.known.2 - l.known.1)) } }

-- apply a law or local lemma whose hypotheses are all premises of the form `p == true`
def Kit.useLemma (K : Kit) (k : Nat) (L : Sequent) (args : List Term) (prems : List Deriv := []) : Kit :=
  match args.mapM K.defined?, L.goal with
  | some ds, .same p (.bool true) =>
    K.learn (p.subst (substOfList (namesOf L.vars) args)) (.lemma k args ds prems)
  | _, _ => K

end EchoKernel.Builder
