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
  | .bvAtoms prems zs atoms dAtoms templates goal d cert =>
    .list [.atom "bvAtoms", .list (prems.map derivOut), natsOut zs, .list (atoms.map termOut), .list (dAtoms.map derivOut),
      .list (templates.map termOut), termOut goal, derivOut d, .str cert]
  | .ring w t u dt du => .list [.atom "ring", natOut w, termOut t, termOut u, derivOut dt, derivOut du]
  | .fieldDefined d i => .list [.atom "fieldDefined", derivOut d, natOut i]
  | .matchDefined t s arms d defs =>
    .list [.atom "matchDefined", tyOut t, termOut s, .list (arms.map termOut), derivOut d, .list (defs.map derivOut)]
  | .andElim d right => .list [.atom "andElim", derivOut d, .atom (if right then "true" else "false")]

partial def proofOut : Proof → SExp
  | .close d => .list [.atom "close", derivOut d]
  | .cut a d p => .list [.atom "cut", atomOut a, derivOut d, proofOut p]
  | .split x gen fresh cases =>
    .list [.atom "split", natOut x, natsOut gen, .list (fresh.map natsOut), .list (cases.map proofOut)]
  | .boolCases t d pt pf => .list [.atom "boolCases", termOut t, derivOut d, proofOut pt, proofOut pf]
  | .induct m k gen d body => .list [.atom "induct", termOut m, natOut k, natsOut gen, derivOut d, proofOut body]

def atomIn : SExp → Except String Atom
  | .list [.atom "defined", t] => return .defined (← term t)
  | .list [.atom "same", t, u] => return .same (← term t) (← term u)
  | e => .error s!"not an atom: {e.render.take 80}"

def natsIn (e : SExp) : Except String (List Nat) := do (← list e).mapM nat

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
  | .list [.atom "ring", w, t, u, dt, du] => return .ring (← nat w) (← term t) (← term u) (← derivIn dt) (← derivIn du)
  | .list [.atom "fieldDefined", d, i] => return .fieldDefined (← derivIn d) (← nat i)
  | .list [.atom "matchDefined", t, s, arms, d, defs] =>
    return .matchDefined (← ty t) (← term s) (← (← list arms).mapM term) (← derivIn d) (← (← list defs).mapM derivIn)
  | .list [.atom "andElim", d, .atom "true"] => return .andElim (← derivIn d) true
  | .list [.atom "andElim", d, .atom "false"] => return .andElim (← derivIn d) false
  | e => .error s!"not a derivation: {e.render.take 80}"

partial def proofIn : SExp → Except String Proof
  | .list [.atom "close", d] => return .close (← derivIn d)
  | .list [.atom "cut", a, d, p] => return .cut (← atomIn a) (← derivIn d) (← proofIn p)
  | .list [.atom "split", x, gen, fresh, cases] =>
    return .split (← nat x) (← natsIn gen) (← (← list fresh).mapM natsIn) (← (← list cases).mapM proofIn)
  | .list [.atom "boolCases", t, d, pt, pf] => return .boolCases (← term t) (← derivIn d) (← proofIn pt) (← proofIn pf)
  | .list [.atom "induct", m, k, gen, d, body] =>
    return .induct (← term m) (← nat k) (← natsIn gen) (← derivIn d) (← proofIn body)
  | e => .error s!"not a proof: {e.render.take 80}"

end EchoKernel.Wire
