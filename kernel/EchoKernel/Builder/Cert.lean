import EchoKernel.Wire

/-
a certificate as text, so it can be stored and handed back. reading one is untrusted: whatever it
reads into is checked like a certificate the builder made
-/

namespace EchoKernel.Wire

def atomOut : Atom → SExp
  | .defined t => .list [.atom "defined", termOut t]
  | .same t u => .list [.atom "same", termOut t, termOut u]

def natOut (n : Nat) : SExp := .atom (toString n)
def natsOut (ns : List Nat) : SExp := .list (ns.map natOut)

def comboOut (c : LinCombo) : SExp := .list [natsOut c.lams, natOut c.mu]
def sideOut (s : LinSide) : SExp := .list [comboOut s.lo, comboOut s.hi]

def linCertOut : LinCert → SExp
  | .close goal refutations => .list [.atom "close", .list (goal.map sideOut), .list (refutations.map natsOut)]
  | .take t a b next => .list [.atom "take", natOut t, sideOut a, sideOut b, linCertOut next]
  | .split t a b l r => .list [.atom "split", natOut t, sideOut a, sideOut b, linCertOut l, linCertOut r]

partial def derivOut : Deriv → SExp
  | .hyp i => .list [.atom "hyp", natOut i]
  | .lemma k args defs prems =>
    .list [.atom "lemma", natOut k, .list (args.map termOut), .list (defs.map derivOut), .list (prems.map derivOut)]
  | .refl t => .list [.atom "refl", termOut t]
  | .symm d => .list [.atom "symm", derivOut d]
  | .trans a b => .list [.atom "trans", derivOut a, derivOut b]
  | .definedOfSame a b => .list [.atom "definedOfSame", derivOut a, derivOut b]
  | .rewrite z t a b => .list [.atom "rewrite", natOut z, atomOut t, derivOut a, derivOut b]
  | .compute t u fuel => .list [.atom "compute", termOut t, termOut u, natOut fuel]
  | .computeDefined t fuel => .list [.atom "computeDefined", termOut t, natOut fuel]
  | .leaf t => .list [.atom "leaf", termOut t]
  | .ctorDefined d c args defs =>
    .list [.atom "ctorDefined", natOut d, natOut c, .list (args.map termOut), .list (defs.map derivOut)]
  | .strict d i => .list [.atom "strict", derivOut d, natOut i]
  | .unfold fn t args defs => .list [.atom "unfold", natOut fn, tyOut t, .list (args.map termOut), .list (defs.map derivOut)]
  | .matchCtor t d c args arms defs =>
    .list [.atom "matchCtor", tyOut t, natOut d, natOut c, .list (args.map termOut), .list (arms.map termOut),
      .list (defs.map derivOut)]
  | .iteTrue c t e d => .list [.atom "iteTrue", termOut c, termOut t, termOut e, derivOut d]
  | .iteFalse c t e d => .list [.atom "iteFalse", termOut c, termOut t, termOut e, derivOut d]
  | .eqTrue d => .list [.atom "eqTrue", derivOut d]
  | .eqRefl t a d => .list [.atom "eqRefl", tyOut t, tyOut a, derivOut d]
  | .opDefined t defs guards => .list [.atom "opDefined", termOut t, .list (defs.map derivOut), .list (guards.map derivOut)]
  | .iteDefined c t e dc dt de =>
    .list [.atom "iteDefined", termOut c, termOut t, termOut e, derivOut dc, derivOut dt, derivOut de]
  | .remBelow t d dPos => .list [.atom "remBelow", termOut t, derivOut d, derivOut dPos]
  | .bvDecide hs goal d cert => .list [.atom "bvDecide", natsOut hs, termOut goal, derivOut d, .str cert]
  | .linAtoms prems zs atoms dAtoms templates goal d cert =>
    .list [.atom "linAtoms", .list (prems.map derivOut), natsOut zs, .list (atoms.map termOut), .list (dAtoms.map derivOut),
      .list (templates.map termOut), termOut goal, derivOut d, linCertOut cert]
  | .bvAtoms prems zs atoms dAtoms templates goal d cert =>
    .list [.atom "bvAtoms", .list (prems.map derivOut), natsOut zs, .list (atoms.map termOut), .list (dAtoms.map derivOut),
      .list (templates.map termOut), termOut goal, derivOut d, .str cert]
  | .ring w t u dt du => .list [.atom "ring", natOut w, termOut t, termOut u, derivOut dt, derivOut du]
  | .fieldDefined d i => .list [.atom "fieldDefined", derivOut d, natOut i]
  | .matchDefined t s arms d defs =>
    .list [.atom "matchDefined", tyOut t, termOut s, .list (arms.map termOut), derivOut d, .list (defs.map derivOut)]
  | .andElim d right => .list [.atom "andElim", derivOut d, .atom (if right then "true" else "false")]

-- a sequence shape: its datatype, element sort and width, then each function it names by its role
def shapeOut (sh : SeqShape) : SExp :=
  let roles := [("count", sh.count), ("fits", sh.fits), ("get", sh.get), ("set", sh.set), ("take", sh.take),
    ("drop", sh.drop), ("cat", sh.cat), ("less", sh.less), ("mismatch", sh.mismatch)]
  .list ([natOut sh.d, tyOut sh.elem, natOut sh.w] ++
    roles.filterMap fun (role, fn) => fn.map fun f => .list [.atom role, natOut f])

def shapeIn : SExp → Except String SeqShape
  | .list (d :: elem :: w :: roles) => do
    let named ← roles.mapM fun e => match e with
      | .list [.atom role, f] => do return (role, ← nat f)
      | e => .error s!"not a role: {e.render.take 80}"
    let byRole := fun (role : String) => named.lookup role
    let d' ← nat d
    let elem' ← ty elem
    let w' ← nat w
    return SeqShape.mk d' elem' w' (byRole "count") (byRole "fits") (byRole "get") (byRole "set") (byRole "take")
      (byRole "drop") (byRole "cat") (byRole "less") (byRole "mismatch")
  | e => .error s!"not a sequence shape: {e.render.take 80}"

partial def proofOut : Proof → SExp
  | .close d => .list [.atom "close", derivOut d]
  | .cut a d p => .list [.atom "cut", atomOut a, derivOut d, proofOut p]
  | .split x gen fresh cases =>
    .list [.atom "split", natOut x, natsOut gen, .list (fresh.map natsOut), .list (cases.map proofOut)]
  | .boolCases t d pt pf => .list [.atom "boolCases", termOut t, derivOut d, proofOut pt, proofOut pf]
  | .induct m k gen d body => .list [.atom "induct", termOut m, natOut k, natsOut gen, derivOut d, proofOut body]
  | .theory k sh => .list [.atom "theory", natOut k, shapeOut sh]

-- a subtree as it is keyed for sharing: each list child by the number it was given
inductive ShareKey where
  | atom (s : String)
  | str (s : String)
  | node (i : Nat)
  deriving BEq, Hashable, Inhabited

structure ShareState where
  ids : Std.HashMap (Array ShareKey) Nat := {}
  nodes : Array (Array ShareKey) := #[]
  uses : Array Nat := #[]

-- every distinct list numbered, its children before it, with how often it appears
partial def shareIndex : SExp → StateM ShareState ShareKey
  | .atom s => pure (.atom s)
  | .str s => pure (.str s)
  | .list xs => do
    let kids ← xs.toArray.mapM shareIndex
    match (← get).ids[kids]? with
    | some i =>
      modify fun st => { st with uses := st.uses.modify i (· + 1) }
      pure (.node i)
    | none => modifyGet fun st =>
      (.node st.nodes.size, { st with ids := st.ids.insert kids st.nodes.size, nodes := st.nodes.push kids, uses := st.uses.push 1 })

-- the text with each repeated subtree written once: `(shared (DEF...) BODY)`, `(@ i)` the i-th DEF.
-- a list of atoms alone is shorter than its reference and stays in place
def SExp.shared (e : SExp) : SExp :=
  let (root, st) := (shareIndex e).run {}
  let back := fun (outs : Array SExp) (k : ShareKey) => match k with
    | .atom s => SExp.atom s
    | .str s => .str s
    | .node j => outs[j]!
  let (outs, defs) := st.nodes.zipIdx.foldl (fun (outs, defs) (kids, i) =>
    let inline := SExp.list (kids.toList.map (back outs))
    let nested := kids.any fun k => k matches .node _
    if st.uses[i]! > 1 && nested then (outs.push (.list [.atom "@", .atom (toString defs.size)]), defs.push inline)
    else (outs.push inline, defs)) ((#[] : Array SExp), (#[] : Array SExp))
  let body := back outs root
  if defs.isEmpty then body else .list [.atom "shared", .list defs.toList, body]

def atomIn : SExp → Except String Atom
  | .list [.atom "defined", t] => return .defined (← term t)
  | .list [.atom "same", t, u] => return .same (← term t) (← term u)
  | e => .error s!"not an atom: {e.render.take 80}"

def natsIn (e : SExp) : Except String (List Nat) := do (← list e).mapM nat

def comboIn : SExp → Except String LinCombo
  | .list [lams, mu] => return ⟨← natsIn lams, ← nat mu⟩
  | e => .error s!"not a combination: {e.render.take 80}"

def sideIn : SExp → Except String LinSide
  | .list [lo, hi] => return ⟨← comboIn lo, ← comboIn hi⟩
  | e => .error s!"not a side: {e.render.take 80}"

partial def linCertIn : SExp → Except String LinCert
  | .list [.atom "close", goal, refutations] =>
    return .close (← (← list goal).mapM sideIn) (← (← list refutations).mapM natsIn)
  | .list [.atom "take", t, a, b, next] => return .take (← nat t) (← sideIn a) (← sideIn b) (← linCertIn next)
  | .list [.atom "split", t, a, b, l, r] =>
    return .split (← nat t) (← sideIn a) (← sideIn b) (← linCertIn l) (← linCertIn r)
  | e => .error s!"not a linear certificate: {e.render.take 80}"

partial def derivIn : SExp → Except String Deriv
  | .list [.atom "hyp", i] => return .hyp (← nat i)
  | .list [.atom "lemma", k, args, defs, prems] =>
    return .lemma (← nat k) (← (← list args).mapM term) (← (← list defs).mapM derivIn) (← (← list prems).mapM derivIn)
  | .list [.atom "refl", t] => return .refl (← term t)
  | .list [.atom "symm", d] => return .symm (← derivIn d)
  | .list [.atom "trans", a, b] => return .trans (← derivIn a) (← derivIn b)
  | .list [.atom "definedOfSame", a, b] => return .definedOfSame (← derivIn a) (← derivIn b)
  | .list [.atom "rewrite", z, t, a, b] => return .rewrite (← nat z) (← atomIn t) (← derivIn a) (← derivIn b)
  | .list [.atom "compute", t, u, f] => return .compute (← term t) (← term u) (← nat f)
  | .list [.atom "computeDefined", t, f] => return .computeDefined (← term t) (← nat f)
  | .list [.atom "leaf", t] => return .leaf (← term t)
  | .list [.atom "ctorDefined", d, c, args, defs] =>
    return .ctorDefined (← nat d) (← nat c) (← (← list args).mapM term) (← (← list defs).mapM derivIn)
  | .list [.atom "strict", d, i] => return .strict (← derivIn d) (← nat i)
  | .list [.atom "unfold", fn, t, args, defs] =>
    return .unfold (← nat fn) (← ty t) (← (← list args).mapM term) (← (← list defs).mapM derivIn)
  | .list [.atom "matchCtor", t, d, c, args, arms, defs] =>
    return .matchCtor (← ty t) (← nat d) (← nat c) (← (← list args).mapM term) (← (← list arms).mapM term)
      (← (← list defs).mapM derivIn)
  | .list [.atom "iteTrue", c, t, e, d] => return .iteTrue (← term c) (← term t) (← term e) (← derivIn d)
  | .list [.atom "iteFalse", c, t, e, d] => return .iteFalse (← term c) (← term t) (← term e) (← derivIn d)
  | .list [.atom "eqTrue", d] => return .eqTrue (← derivIn d)
  | .list [.atom "eqRefl", t, a, d] => return .eqRefl (← ty t) (← ty a) (← derivIn d)
  | .list [.atom "opDefined", t, defs, guards] =>
    return .opDefined (← term t) (← (← list defs).mapM derivIn) (← (← list guards).mapM derivIn)
  | .list [.atom "iteDefined", c, t, e, dc, dt, de] =>
    return .iteDefined (← term c) (← term t) (← term e) (← derivIn dc) (← derivIn dt) (← derivIn de)
  | .list [.atom "remBelow", t, d, dPos] => return .remBelow (← term t) (← derivIn d) (← derivIn dPos)
  | .list [.atom "bvDecide", hs, goal, d, cert] => return .bvDecide (← natsIn hs) (← term goal) (← derivIn d) (← str cert)
  | .list [.atom "bvAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .bvAtoms (← (← list prems).mapM derivIn) (← natsIn zs) (← (← list atoms).mapM term) (← (← list dAtoms).mapM derivIn)
      (← (← list templates).mapM term) (← term goal) (← derivIn d) (← str cert)
  | .list [.atom "linAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .linAtoms (← (← list prems).mapM derivIn) (← natsIn zs) (← (← list atoms).mapM term) (← (← list dAtoms).mapM derivIn)
      (← (← list templates).mapM term) (← term goal) (← derivIn d) (← linCertIn cert)
  | .list [.atom "ring", w, t, u, dt, du] => return .ring (← nat w) (← term t) (← term u) (← derivIn dt) (← derivIn du)
  | .list [.atom "fieldDefined", d, i] => return .fieldDefined (← derivIn d) (← nat i)
  | .list [.atom "matchDefined", t, s, arms, d, defs] =>
    return .matchDefined (← ty t) (← term s) (← (← list arms).mapM term) (← derivIn d) (← (← list defs).mapM derivIn)
  | .list [.atom "andElim", d, .atom "true"] => return .andElim (← derivIn d) true
  | .list [.atom "andElim", d, .atom "false"] => return .andElim (← derivIn d) false
  | e => .error s!"not a derivation: {e.render.take 80}"

-- `(shared (DEF...) BODY)` read back: `(@ i)` is the i-th definition, which comes before its uses
partial def unshare (defs : Array SExp) : SExp → Except String SExp
  | .list [.atom "@", i] => do
    let i ← nat i
    match defs[i]? with
    | some d => pure d
    | none => throw s!"a shared subtree read before it is defined: {i}"
  | .list xs => return .list (← xs.mapM (unshare defs))
  | e => pure e

partial def proofIn : SExp → Except String Proof
  | .list [.atom "shared", .list defs, body] => do
    let defs ← defs.foldlM (fun acc d => return acc.push (← unshare acc d)) #[]
    proofIn (← unshare defs body)
  | .list [.atom "close", d] => return .close (← derivIn d)
  | .list [.atom "cut", a, d, p] => return .cut (← atomIn a) (← derivIn d) (← proofIn p)
  | .list [.atom "split", x, gen, fresh, cases] =>
    return .split (← nat x) (← natsIn gen) (← (← list fresh).mapM natsIn) (← (← list cases).mapM proofIn)
  | .list [.atom "boolCases", t, d, pt, pf] => return .boolCases (← term t) (← derivIn d) (← proofIn pt) (← proofIn pf)
  | .list [.atom "induct", m, k, gen, d, body] =>
    return .induct (← term m) (← nat k) (← natsIn gen) (← derivIn d) (← proofIn body)
  | .list [.atom "theory", k, sh] => return .theory (← nat k) (← shapeIn sh)
  | e => .error s!"not a proof: {e.render.take 80}"

end EchoKernel.Wire
