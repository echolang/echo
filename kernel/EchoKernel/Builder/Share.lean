import EchoKernel.Logic.Check
import Std.Data.HashMap

/-
a derivation the search reached twice, made a `lets` entry the checker checks once. the search's
proofs are graphs, a fact's normalization sitting in every rewrite by it, and the checker walks a
`Deriv` as a tree: here each derivation is written as the table of the subderivations it reaches
more than once, then its body, each repeat a `ref`. untrusted: what it writes is checked
-/

namespace EchoKernel.Builder
open EchoKernel

-- the derivations a node holds, in the order `withKids` takes them back
def _root_.EchoKernel.Deriv.kids : Deriv → List Deriv
  | .lemma _ _ defs prems => defs ++ prems
  | .symm d | .strict d _ | .iteTrue _ _ _ d | .iteFalse _ _ _ d | .eqTrue d | .eqRefl _ _ d
  | .divParts _ _ _ d _ | .sdivParts _ _ _ d _ | .shiftAs _ d | .sshrParts _ _ _ d _ | .zeroDiv _ d | .notNot _ d | .bvDecide _ _ d _ | .fieldDefined d _ | .andElim d _ => [d]
  | .trans a b | .definedOfSame a b | .rewrite _ _ a b | .remBelow _ a b | .ring _ _ _ a b => [a, b]
  | .ctorDefined _ _ _ defs | .opaqueDefined _ _ _ defs | .unfold _ _ _ defs | .matchCtor _ _ _ _ _ defs => defs
  | .opDefined _ defs guards => defs ++ guards
  | .iteDefined _ _ _ a b c => [a, b, c]
  | .bvAtoms prems _ _ dAtoms _ _ d _ | .linAtoms prems _ _ dAtoms _ _ d _ => prems ++ dAtoms ++ [d]
  | .matchDefined _ _ _ d defs => d :: defs
  | .lets ds body => ds ++ [body]
  | .hyp _ | .refl _ | .compute .. | .computeDefined .. | .leaf _ | .ref _ => []

-- the node with its derivations replaced, as many as `kids` gave
def _root_.EchoKernel.Deriv.withKids (d : Deriv) (ks : List Deriv) : Deriv :=
  let one := ks.headD d
  let two := ks.getD 1 d
  match d with
  | .lemma k args defs _ => .lemma k args (ks.take defs.length) (ks.drop defs.length)
  | .symm _ => .symm one
  | .strict _ i => .strict one i
  | .iteTrue c t e _ => .iteTrue c t e one
  | .iteFalse c t e _ => .iteFalse c t e one
  | .eqTrue _ => .eqTrue one
  | .eqRefl ty aty _ => .eqRefl ty aty one
  | .divParts a ty c _ k => .divParts a ty c one k
  | .sdivParts a ty c _ k => .sdivParts a ty c one k
  | .shiftAs t _ => .shiftAs t one
  | .sshrParts a ty k _ j => .sshrParts a ty k one j
  | .zeroDiv t _ => .zeroDiv t one
  | .notNot t _ => .notNot t one
  | .bvDecide hs goal _ cert => .bvDecide hs goal one cert
  | .fieldDefined _ i => .fieldDefined one i
  | .andElim _ right => .andElim one right
  | .trans .. => .trans one two
  | .definedOfSame .. => .definedOfSame one two
  | .rewrite z template .. => .rewrite z template one two
  | .remBelow t .. => .remBelow t one two
  | .ring w t u .. => .ring w t u one two
  | .ctorDefined dt c args _ => .ctorDefined dt c args ks
  | .opaqueDefined fn ty args _ => .opaqueDefined fn ty args ks
  | .unfold fn ty args _ => .unfold fn ty args ks
  | .matchCtor ty dt c args arms _ => .matchCtor ty dt c args arms ks
  | .opDefined t defs _ => .opDefined t (ks.take defs.length) (ks.drop defs.length)
  | .iteDefined c t e .. => .iteDefined c t e one two (ks.getD 2 d)
  | .bvAtoms prems zs atoms dAtoms templates goal _ cert =>
    .bvAtoms (ks.take prems.length) zs atoms ((ks.drop prems.length).take dAtoms.length) templates goal
      (ks.getD (prems.length + dAtoms.length) d) cert
  | .linAtoms prems zs atoms dAtoms templates goal _ cert =>
    .linAtoms (ks.take prems.length) zs atoms ((ks.drop prems.length).take dAtoms.length) templates goal
      (ks.getD (prems.length + dAtoms.length) d) cert
  | .matchDefined ty s arms _ defs => .matchDefined ty s arms one (ks.drop 1)
  | .lets ds _ => .lets (ks.take ds.length) (ks.getD ds.length d)
  | d => d

-- not worth an entry: reading one back costs what checking it does
def _root_.EchoKernel.Deriv.cheap : Deriv → Bool
  | .hyp _ | .leaf _ | .refl _ | .ref _ => true
  | _ => false

-- how often each object is reached, counting a repeat without walking below it again
unsafe def countUses (d : Deriv) : StateM (Std.HashMap USize Nat) Unit := do
  let k := ptrAddrUnsafe d
  match (← get)[k]? with
  | some n => modify (·.insert k (n + 1))
  | none =>
    modify (·.insert k 1)
    for c in d.kids do countUses c

structure ShareState where
  -- what each object reached more than once became, a `ref` to its entry
  done : Std.HashMap USize Deriv := {}
  table : Array Deriv := #[]

-- each object reached more than once an entry, its own repeats `ref`s to the entries before it
unsafe def hoist (uses : Std.HashMap USize Nat) (d : Deriv) : StateM ShareState Deriv := do
  let k := ptrAddrUnsafe d
  if let some r := (← get).done[k]? then return r
  let kids ← d.kids.mapM (hoist uses)
  let d' := d.withKids kids
  if d.cheap || uses.getD k 0 < 2 then return d'
  let r := Deriv.ref (← get).table.size
  modify fun st => { st with table := st.table.push d', done := st.done.insert k r }
  return r

-- a derivation as its table and body. one that is a `lets` already keeps its own
unsafe def shareDerivUnsafe (d : Deriv) : Deriv :=
  if d matches .lets .. then d else
  let uses := ((countUses d).run {}).2
  let (body, st) := (hoist uses d).run {}
  if st.table.isEmpty then d else .lets st.table.toList body

@[implemented_by shareDerivUnsafe]
def shareDeriv (d : Deriv) : Deriv := d

-- every derivation of a proof shared within itself: each is checked in a context of its own
partial def shareProof : Proof → Proof
  | .close d => .close (shareDeriv d)
  | .cut a d p => .cut a (shareDeriv d) (shareProof p)
  | .split x gen fresh cases => .split x gen fresh (cases.map shareProof)
  | .boolCases t d pt pf => .boolCases t (shareDeriv d) (shareProof pt) (shareProof pf)
  | .induct m k gen d body => .induct m k gen (shareDeriv d) (shareProof body)
  | .name t z d body => .name t z (shareDeriv d) (shareProof body)
  | p@(.theory ..) => p
  | .lemma L pL body => .lemma L (shareProof pL) (shareProof body)

end EchoKernel.Builder
