import EchoKernel.Wire
import Std.Data.HashMap
import Std.Data.HashSet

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

def intOut (n : Int) : SExp := .atom (toString n)
def linOut (L : Lin) : SExp := .list [.list (L.coefs.map intOut), intOut L.const]

-- a refutation with no cut is its multipliers alone, as one was before cuts
def refOut (r : LinRef) : SExp :=
  if r.cuts.isEmpty then natsOut r.lams
  else .list [.atom "cut", .list (r.cuts.map fun (c, T) => .list [comboOut c, linOut T]), natsOut r.lams]

def linCertOut : LinCert → SExp
  | .close goal refutations => .list [.atom "close", .list (goal.map sideOut), .list (refutations.map refOut)]
  | .take t a b next => .list [.atom "take", natOut t, sideOut a, sideOut b, linCertOut next]
  | .split t a b l r => .list [.atom "split", natOut t, sideOut a, sideOut b, linCertOut l, linCertOut r]
  | .cut c T next => .list [.atom "cut", comboOut c, linOut T, linCertOut next]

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
  | .opaqueDefined fn t args defs =>
    .list [.atom "opaqueDefined", natOut fn, tyOut t, .list (args.map termOut), .list (defs.map derivOut)]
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
  | .divParts a ty c d k => .list [.atom "divParts", termOut a, tyOut ty, natOut c, derivOut d, natOut k]
  | .sdivParts a ty c d k => .list [.atom "sdivParts", termOut a, tyOut ty, natOut c, derivOut d, natOut k]
  | .shiftAs t d => .list [.atom "shiftAs", termOut t, derivOut d]
  | .sshrParts a ty k d j => .list [.atom "sshrParts", termOut a, tyOut ty, natOut k, derivOut d, natOut j]
  | .zeroDiv t d => .list [.atom "zeroDiv", termOut t, derivOut d]
  | .notNot t d => .list [.atom "notNot", termOut t, derivOut d]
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
  | .ref i => .list [.atom "ref", natOut i]
  | .lets ds body => .list [.atom "lets", .list (ds.map derivOut), derivOut body]

-- a sequence shape: its datatype, element sort and width, then each function it names by its role
def shapeOut (sh : SeqShape) : SExp :=
  let roles := [("count", sh.count), ("fits", sh.fits), ("get", sh.get), ("set", sh.set), ("take", sh.take),
    ("drop", sh.drop), ("cat", sh.cat), ("less", sh.less), ("mismatch", sh.mismatch),
    ("grow", sh.grow)]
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
      (byRole "drop") (byRole "cat") (byRole "less") (byRole "mismatch") (byRole "grow")
  | e => .error s!"not a sequence shape: {e.render.take 80}"

-- a sequent's variables, each with its sort
def varsOut (vars : List (Nat × Ty)) : SExp := .list (vars.map fun (i, t) => .list [natOut i, tyOut t])

def varsIn (e : SExp) : Except String (List (Nat × Ty)) := do
  (← list e).mapM fun
    | .list [i, t] => return (← nat i, ← ty t)
    | e => .error s!"not a variable: {e.render.take 80}"

partial def proofOut : Proof → SExp
  | .close d => .list [.atom "close", derivOut d]
  | .cut a d p => .list [.atom "cut", atomOut a, derivOut d, proofOut p]
  | .split x gen fresh cases =>
    .list [.atom "split", natOut x, natsOut gen, .list (fresh.map natsOut), .list (cases.map proofOut)]
  | .boolCases t d pt pf => .list [.atom "boolCases", termOut t, derivOut d, proofOut pt, proofOut pf]
  | .induct m k gen d body => .list [.atom "induct", termOut m, natOut k, natsOut gen, derivOut d, proofOut body]
  | .name t z d body => .list [.atom "name", termOut t, natOut z, derivOut d, proofOut body]
  | .theory k sh => .list [.atom "theory", natOut k, shapeOut sh]
  | .lemma L pL body =>
    .list [.atom "lemma", varsOut L.vars, .list (L.hyps.map atomOut), atomOut L.goal, proofOut pL, proofOut body]

-- a subtree of a certificate's text: an atom, a string, or the list of one number
inductive ShareKey where
  | atom (s : String)
  | str (s : String)
  | node (i : Nat)
  deriving BEq, Hashable, Inhabited

-- every distinct list of the text by its number, with how often it is written, and the number of each
-- object of the proof written before, by its address. a proof is a graph: written out as a tree it can be
-- thousands of times its size
structure ShareState where
  ids : Std.HashMap (Array ShareKey) Nat := {}
  nodes : Array (Array ShareKey) := #[]
  uses : Array Nat := #[]
  seen : Std.HashMap USize ShareKey := {}

abbrev Writes := StateM ShareState

-- one more use of a list
def again (k : ShareKey) : Writes ShareKey := do
  if let .node i := k then modify fun st => { st with uses := st.uses.modify i (· + 1) }
  return k

-- a list by its number, a new one only where none before it says the same
def lst (kids : List ShareKey) : Writes ShareKey := do
  let kids := kids.toArray
  match (← get).ids[kids]? with
  | some i => again (.node i)
  | none => modifyGet fun st =>
    (.node st.nodes.size, { st with ids := st.ids.insert kids st.nodes.size, nodes := st.nodes.push kids, uses := st.uses.push 1 })

def lstM {α : Type} (xs : List α) (f : α → Writes ShareKey) : Writes ShareKey := do lst (← xs.mapM f)

partial def ofSExp : SExp → Writes ShareKey
  | .atom s => pure (.atom s)
  | .str s => pure (.str s)
  | .list xs => lstM xs ofSExp

def natKey (n : Nat) : ShareKey := .atom (toString n)
def tyKey (ty : Ty) : Writes ShareKey := ofSExp (tyOut ty)

unsafe def memoU {α : Type} (x : α) (f : Unit → Writes ShareKey) : Writes ShareKey := do
  let k := ptrAddrUnsafe x
  match (← get).seen[k]? with
  | some e => again e
  | none =>
    let e ← f ()
    modify fun st => { st with seen := st.seen.insert k e }
    pure e

-- as `termOut` writes it
unsafe def termOutU (t : Term) : Writes ShareKey :=
  if t.isLeaf then ofSExp (termOut t) else memoU t fun _ => do match t with
  | .ctor d c args => lst (.atom "c" :: natKey d :: natKey c :: (← args.mapM termOutU))
  | .app f ty args => lst (.atom "a" :: natKey f :: (← tyKey ty) :: (← args.mapM termOutU))
  | .match ty s arms => lst (.atom "m" :: (← tyKey ty) :: (← termOutU s) :: (← arms.mapM termOutU))
  | .ite c a b => lst [.atom "if", ← termOutU c, ← termOutU a, ← termOutU b]
  | .un o ty aty x => lst [.atom "u", .atom (opName o), ← tyKey ty, ← tyKey aty, ← termOutU x]
  | .bin o ty aty x y => lst [.atom "o", .atom (opName o), ← tyKey ty, ← tyKey aty, ← termOutU x, ← termOutU y]
  | t => ofSExp (termOut t)

unsafe def atomOutU : Atom → Writes ShareKey
  | .defined t => do lst [.atom "defined", ← termOutU t]
  | .same t u => do lst [.atom "same", ← termOutU t, ← termOutU u]

mutual
unsafe def derivOutU (d : Deriv) : Writes ShareKey := memoU d fun _ => do match d with
  | .hyp i => lst [.atom "hyp", natKey i]
  | .lemma k args defs prems =>
    lst [.atom "lemma", natKey k, ← lstM args termOutU, ← lstM defs derivOutU, ← lstM prems derivOutU]
  | .refl t => lst [.atom "refl", (← termOutU t)]
  | .symm d => lst [.atom "symm", (← derivOutU d)]
  | .trans a b => lst [.atom "trans", (← derivOutU a), (← derivOutU b)]
  | .definedOfSame a b => lst [.atom "definedOfSame", (← derivOutU a), (← derivOutU b)]
  | .rewrite z t a b => lst [.atom "rewrite", natKey z, (← atomOutU t), (← derivOutU a), (← derivOutU b)]
  | .compute t u fuel => lst [.atom "compute", (← termOutU t), (← termOutU u), natKey fuel]
  | .computeDefined t fuel => lst [.atom "computeDefined", (← termOutU t), natKey fuel]
  | .leaf t => lst [.atom "leaf", (← termOutU t)]
  | .ctorDefined d c args defs =>
    lst [.atom "ctorDefined", natKey d, natKey c, ← lstM args termOutU, ← lstM defs derivOutU]
  | .opaqueDefined fn t args defs =>
    lst [.atom "opaqueDefined", natKey fn, ← tyKey t, ← lstM args termOutU, ← lstM defs derivOutU]
  | .strict d i => lst [.atom "strict", (← derivOutU d), natKey i]
  | .unfold fn t args defs => lst [.atom "unfold", natKey fn, ← tyKey t, ← lstM args termOutU, ← lstM defs derivOutU]
  | .matchCtor t d c args arms defs =>
    lst [.atom "matchCtor", ← tyKey t, natKey d, natKey c, ← lstM args termOutU, ← lstM arms termOutU,
      ← lstM defs derivOutU]
  | .iteTrue c t e d => lst [.atom "iteTrue", (← termOutU c), (← termOutU t), (← termOutU e), (← derivOutU d)]
  | .iteFalse c t e d => lst [.atom "iteFalse", (← termOutU c), (← termOutU t), (← termOutU e), (← derivOutU d)]
  | .eqTrue d => lst [.atom "eqTrue", (← derivOutU d)]
  | .eqRefl t a d => lst [.atom "eqRefl", ← tyKey t, ← tyKey a, (← derivOutU d)]
  | .opDefined t defs guards => lst [.atom "opDefined", (← termOutU t), ← lstM defs derivOutU, ← lstM guards derivOutU]
  | .iteDefined c t e dc dt de =>
    lst [.atom "iteDefined", (← termOutU c), (← termOutU t), (← termOutU e), (← derivOutU dc), (← derivOutU dt), (← derivOutU de)]
  | .remBelow t d dPos => lst [.atom "remBelow", (← termOutU t), (← derivOutU d), (← derivOutU dPos)]
  | .divParts a ty c d k => lst [.atom "divParts", (← termOutU a), ← tyKey ty, natKey c, (← derivOutU d), natKey k]
  | .sdivParts a ty c d k => lst [.atom "sdivParts", (← termOutU a), ← tyKey ty, natKey c, (← derivOutU d), natKey k]
  | .shiftAs t d => lst [.atom "shiftAs", (← termOutU t), (← derivOutU d)]
  | .sshrParts a ty k d j => lst [.atom "sshrParts", (← termOutU a), ← tyKey ty, natKey k, (← derivOutU d), natKey j]
  | .zeroDiv t d => lst [.atom "zeroDiv", (← termOutU t), (← derivOutU d)]
  | .notNot t d => lst [.atom "notNot", (← termOutU t), (← derivOutU d)]
  | .bvDecide hs goal d cert => lst [.atom "bvDecide", ← ofSExp (natsOut hs), (← termOutU goal), (← derivOutU d), .str cert]
  | .linAtoms prems zs atoms dAtoms templates goal d cert =>
    lst [.atom "linAtoms", ← lstM prems derivOutU, ← ofSExp (natsOut zs), ← lstM atoms termOutU, ← lstM dAtoms derivOutU,
      ← lstM templates termOutU, (← termOutU goal), (← derivOutU d), ← ofSExp (linCertOut cert)]
  | .bvAtoms prems zs atoms dAtoms templates goal d cert =>
    lst [.atom "bvAtoms", ← lstM prems derivOutU, ← ofSExp (natsOut zs), ← lstM atoms termOutU, ← lstM dAtoms derivOutU,
      ← lstM templates termOutU, (← termOutU goal), (← derivOutU d), .str cert]
  | .ring w t u dt du => lst [.atom "ring", natKey w, (← termOutU t), (← termOutU u), (← derivOutU dt), (← derivOutU du)]
  | .fieldDefined d i => lst [.atom "fieldDefined", (← derivOutU d), natKey i]
  | .matchDefined t s arms d defs =>
    lst [.atom "matchDefined", ← tyKey t, (← termOutU s), ← lstM arms termOutU, (← derivOutU d), ← lstM defs derivOutU]
  | .andElim d right => lst [.atom "andElim", (← derivOutU d), .atom (if right then "true" else "false")]
  | .ref i => lst [.atom "ref", natKey i]
  | .lets ds body => lst [.atom "lets", ← lstM ds derivOutU, (← derivOutU body)]


unsafe def proofOutU (p : Proof) : Writes ShareKey := memoU p fun _ => do match p with
  | .close d => lst [.atom "close", (← derivOutU d)]
  | .cut a d p => lst [.atom "cut", (← atomOutU a), (← derivOutU d), (← proofOutU p)]
  | .split x gen fresh cases =>
    lst [.atom "split", natKey x, ← ofSExp (natsOut gen), ← ofSExp (.list (fresh.map natsOut)), ← lstM cases proofOutU]
  | .boolCases t d pt pf => lst [.atom "boolCases", (← termOutU t), (← derivOutU d), (← proofOutU pt), (← proofOutU pf)]
  | .induct m k gen d body => lst [.atom "induct", (← termOutU m), natKey k, ← ofSExp (natsOut gen), (← derivOutU d), (← proofOutU body)]
  | .name t z d body => lst [.atom "name", (← termOutU t), natKey z, (← derivOutU d), (← proofOutU body)]
  | .theory k sh => lst [.atom "theory", natKey k, ← ofSExp (shapeOut sh)]
  | .lemma L pL body =>
    lst [.atom "lemma", ← ofSExp (varsOut L.vars), ← lstM L.hyps atomOutU, (← atomOutU L.goal), (← proofOutU pL),
      (← proofOutU body)]
end

-- the text of `root` with each repeated subtree written once: `(shared (DEF...) BODY)`, `(@ i)` the i-th DEF.
-- a list of atoms alone is shorter than its reference and stays in place
def ShareState.text (st : ShareState) (root : ShareKey) : SExp :=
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

-- `render`, onto the end of one text: a certificate is megabytes, and joining the texts of its parts
-- copies each once per list around it
partial def SExp.renderTo (out : String) : SExp → String
  | .atom s => out ++ s
  | .str s => (s.foldl (fun (out : String) c =>
      if c == '\n' then out ++ "\\n" else if c == '"' || c == '\\' then (out.push '\\').push c else out.push c) (out.push '"')).push '"'
  | .list xs => ((xs.foldl (fun (acc : String × Bool) x =>
      (x.renderTo (if acc.2 then acc.1.push ' ' else acc.1), true)) (out.push '(', false)).1).push ')'

unsafe def certificateTextUnsafe (p : Proof) : String :=
  let (root, st) := (proofOutU p).run {}
  (st.text root).renderTo ""

-- a proof's certificate as one line, each repeated subtree written once
@[implemented_by certificateTextUnsafe]
def certificateText (p : Proof) : String := (proofOut p).render

-- the numbers a certificate's text names something by: functions, datatypes, facts known
structure Numbers where
  functions : List Nat := []
  datatypes : List Nat := []
  facts : List Nat := []

def ShareState.numbers (st : ShareState) : Numbers :=
  let into := fun (seen : Std.HashSet Nat) (k : Option ShareKey) => match k with
    | some (ShareKey.atom a) => match a.toNat? with
      | some n => seen.insert n
      | none => seen
    | _ => seen
  let (fns, data, facts) := st.nodes.foldl (fun (fns, data, facts) kids =>
    match (match kids[0]? with | some (ShareKey.atom a) => a | _ => "") with
    | "a" | "unfold" | "opaqueDefined" => (into fns kids[1]?, data, facts)
    | "d" | "c" | "ctorDefined" => (fns, into data kids[1]?, facts)
    | "matchCtor" => (fns, into data kids[2]?, facts)
    | "lemma" => (fns, data, into facts kids[1]?)
    | _ => (fns, data, facts)) (({} : Std.HashSet Nat), ({} : Std.HashSet Nat), ({} : Std.HashSet Nat))
  let sorted := fun (seen : Std.HashSet Nat) => seen.toList.mergeSort (· ≤ ·)
  { functions := sorted fns, datatypes := sorted data, facts := sorted facts }

unsafe def certificateNumberedUnsafe (p : Proof) : String × Numbers :=
  let (root, st) := (proofOutU p).run {}
  ((st.text root).renderTo "", st.numbers)

-- the same, with the numbers it names something by
@[implemented_by certificateNumberedUnsafe]
def certificateNumbered (p : Proof) : String × Numbers := (certificateText p, {})

-- a line of bytes read as `Wire.read` reads its characters, each byte looked at in place: a line that holds
-- a certificate is megabytes. read by nothing but what the builder is offered
partial def scanMany (text : ByteArray) (at_ : Nat) (acc : Array SExp) : Except String (List SExp × Nat) :=
  if at_ ≥ text.size then .ok (acc.toList, at_) else
  let c := text.get! at_
  if blank c then scanMany text (at_ + 1) acc
  else if c == 41 then .ok (acc.toList, at_ + 1)
  else if c == 40 then
    match scanMany text (at_ + 1) #[] with
    | .ok (xs, next) => scanMany text next (acc.push (.list xs))
    | .error e => .error e
  else if c == 34 then
    match quoted (at_ + 1) (at_ + 1) ByteArray.empty with
    | some (s, next) => scanMany text next (acc.push (.str (String.fromUTF8! s)))
    | none => .error "an unterminated string"
  else
    let stop := word at_
    scanMany text stop (acc.push (.atom (String.fromUTF8! (text.extract at_ stop))))
where
  blank (c : UInt8) : Bool := c == 32 || c == 9 || c == 10 || c == 13
  word (i : Nat) : Nat :=
    if i ≥ text.size then i else
    let c := text.get! i
    if blank c || c == 40 || c == 41 || c == 34 then i else word (i + 1)
  -- what lies between two escapes is copied at once
  quoted (start i : Nat) (out : ByteArray) : Option (ByteArray × Nat) :=
    if i ≥ text.size then none else
    let c := text.get! i
    if c == 34 then some (out ++ text.extract start i, i + 1)
    else if c == 92 then
      if i + 1 ≥ text.size then none else
      let e := text.get! (i + 1)
      quoted (i + 2) (i + 2) ((out ++ text.extract start i).push (if e == 110 then 10 else e))
    else quoted start (i + 1) out

def scan (line : String) : Except String (List SExp) := do
  let text := line.toUTF8
  let (xs, next) ← scanMany text 0 #[]
  if next == text.size then .ok xs else .error "a closing parenthesis too many"

def termIn (e : SExp) : Except String Term := term e

def atomIn : SExp → Except String Atom
  | .list [.atom "defined", t] => return .defined (← termIn t)
  | .list [.atom "same", t, u] => return .same (← termIn t) (← termIn u)
  | e => .error s!"not an atom: {e.render.take 80}"

def natsIn (e : SExp) : Except String (List Nat) := do (← list e).mapM nat

def comboIn : SExp → Except String LinCombo
  | .list [lams, mu] => return ⟨← natsIn lams, ← nat mu⟩
  | e => .error s!"not a combination: {e.render.take 80}"

def sideIn : SExp → Except String LinSide
  | .list [lo, hi] => return ⟨← comboIn lo, ← comboIn hi⟩
  | e => .error s!"not a side: {e.render.take 80}"

def intIn : SExp → Except String Int
  | .atom a => match a.toInt? with
    | some n => .ok n
    | none => .error s!"not an integer: {a}"
  | e => .error s!"not an integer: {e.render.take 80}"

def linIn : SExp → Except String Lin
  | .list [coefs, c] => return ⟨← (← list coefs).mapM intIn, ← intIn c⟩
  | e => .error s!"not a linear form: {e.render.take 80}"

def refIn : SExp → Except String LinRef
  | .list [.atom "cut", cuts, lams] => do
    let cs ← (← list cuts).mapM fun e => match e with
      | .list [c, T] => return (← comboIn c, ← linIn T)
      | e => .error s!"not a cut: {e.render.take 80}"
    return ⟨cs, ← natsIn lams⟩
  | e => return ⟨[], ← natsIn e⟩

partial def linCertIn : SExp → Except String LinCert
  | .list [.atom "close", goal, refutations] =>
    return .close (← (← list goal).mapM sideIn) (← (← list refutations).mapM refIn)
  | .list [.atom "take", t, a, b, next] => return .take (← nat t) (← sideIn a) (← sideIn b) (← linCertIn next)
  | .list [.atom "split", t, a, b, l, r] =>
    return .split (← nat t) (← sideIn a) (← sideIn b) (← linCertIn l) (← linCertIn r)
  | .list [.atom "cut", c, T, next] => return .cut (← comboIn c) (← linIn T) (← linCertIn next)
  | e => .error s!"not a linear certificate: {e.render.take 80}"

partial def derivIn : SExp → Except String Deriv
  | .list [.atom "hyp", i] => return .hyp (← nat i)
  | .list [.atom "lemma", k, args, defs, prems] =>
    return .lemma (← nat k) (← (← list args).mapM termIn) (← (← list defs).mapM derivIn) (← (← list prems).mapM derivIn)
  | .list [.atom "refl", t] => return .refl (← termIn t)
  | .list [.atom "symm", d] => return .symm (← derivIn d)
  | .list [.atom "trans", a, b] => return .trans (← derivIn a) (← derivIn b)
  | .list [.atom "definedOfSame", a, b] => return .definedOfSame (← derivIn a) (← derivIn b)
  | .list [.atom "rewrite", z, t, a, b] => return .rewrite (← nat z) (← atomIn t) (← derivIn a) (← derivIn b)
  | .list [.atom "compute", t, u, f] => return .compute (← termIn t) (← termIn u) (← nat f)
  | .list [.atom "computeDefined", t, f] => return .computeDefined (← termIn t) (← nat f)
  | .list [.atom "leaf", t] => return .leaf (← termIn t)
  | .list [.atom "ctorDefined", d, c, args, defs] =>
    return .ctorDefined (← nat d) (← nat c) (← (← list args).mapM termIn) (← (← list defs).mapM derivIn)
  | .list [.atom "opaqueDefined", fn, t, args, defs] =>
    return .opaqueDefined (← nat fn) (← ty t) (← (← list args).mapM termIn) (← (← list defs).mapM derivIn)
  | .list [.atom "strict", d, i] => return .strict (← derivIn d) (← nat i)
  | .list [.atom "unfold", fn, t, args, defs] =>
    return .unfold (← nat fn) (← ty t) (← (← list args).mapM termIn) (← (← list defs).mapM derivIn)
  | .list [.atom "matchCtor", t, d, c, args, arms, defs] =>
    return .matchCtor (← ty t) (← nat d) (← nat c) (← (← list args).mapM termIn) (← (← list arms).mapM termIn)
      (← (← list defs).mapM derivIn)
  | .list [.atom "iteTrue", c, t, e, d] => return .iteTrue (← termIn c) (← termIn t) (← termIn e) (← derivIn d)
  | .list [.atom "iteFalse", c, t, e, d] => return .iteFalse (← termIn c) (← termIn t) (← termIn e) (← derivIn d)
  | .list [.atom "eqTrue", d] => return .eqTrue (← derivIn d)
  | .list [.atom "eqRefl", t, a, d] => return .eqRefl (← ty t) (← ty a) (← derivIn d)
  | .list [.atom "opDefined", t, defs, guards] =>
    return .opDefined (← termIn t) (← (← list defs).mapM derivIn) (← (← list guards).mapM derivIn)
  | .list [.atom "iteDefined", c, t, e, dc, dt, de] =>
    return .iteDefined (← termIn c) (← termIn t) (← termIn e) (← derivIn dc) (← derivIn dt) (← derivIn de)
  | .list [.atom "remBelow", t, d, dPos] => return .remBelow (← termIn t) (← derivIn d) (← derivIn dPos)
  | .list [.atom "divParts", a, t, c, d, k] => return .divParts (← termIn a) (← ty t) (← nat c) (← derivIn d) (← nat k)
  | .list [.atom "sdivParts", a, t, c, d, k] => return .sdivParts (← termIn a) (← ty t) (← nat c) (← derivIn d) (← nat k)
  | .list [.atom "shiftAs", t, d] => return .shiftAs (← termIn t) (← derivIn d)
  | .list [.atom "sshrParts", a, t, k, d, j] => return .sshrParts (← termIn a) (← ty t) (← nat k) (← derivIn d) (← nat j)
  | .list [.atom "zeroDiv", t, d] => return .zeroDiv (← termIn t) (← derivIn d)
  | .list [.atom "notNot", t, d] => return .notNot (← termIn t) (← derivIn d)
  | .list [.atom "bvDecide", hs, goal, d, cert] => return .bvDecide (← natsIn hs) (← termIn goal) (← derivIn d) (← str cert)
  | .list [.atom "bvAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .bvAtoms (← (← list prems).mapM derivIn) (← natsIn zs) (← (← list atoms).mapM termIn) (← (← list dAtoms).mapM derivIn)
      (← (← list templates).mapM termIn) (← termIn goal) (← derivIn d) (← str cert)
  | .list [.atom "linAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .linAtoms (← (← list prems).mapM derivIn) (← natsIn zs) (← (← list atoms).mapM termIn) (← (← list dAtoms).mapM derivIn)
      (← (← list templates).mapM termIn) (← termIn goal) (← derivIn d) (← linCertIn cert)
  | .list [.atom "ring", w, t, u, dt, du] => return .ring (← nat w) (← termIn t) (← termIn u) (← derivIn dt) (← derivIn du)
  | .list [.atom "fieldDefined", d, i] => return .fieldDefined (← derivIn d) (← nat i)
  | .list [.atom "matchDefined", t, s, arms, d, defs] =>
    return .matchDefined (← ty t) (← termIn s) (← (← list arms).mapM termIn) (← derivIn d) (← (← list defs).mapM derivIn)
  | .list [.atom "andElim", d, .atom "true"] => return .andElim (← derivIn d) true
  | .list [.atom "andElim", d, .atom "false"] => return .andElim (← derivIn d) false
  | .list [.atom "ref", i] => return .ref (← nat i)
  | .list [.atom "lets", ds, body] => return .lets (← (← list ds).mapM derivIn) (← derivIn body)
  | e => .error s!"not a derivation: {e.render.take 80}"

partial def proofIn : SExp → Except String Proof
  | .list [.atom "shared", .list defs, body] => do
    proofIn (← unshare (← sharedDefs defs #[]) body)
  | .list [.atom "close", d] => return .close (← derivIn d)
  | .list [.atom "cut", a, d, p] => return .cut (← atomIn a) (← derivIn d) (← proofIn p)
  | .list [.atom "split", x, gen, fresh, cases] =>
    return .split (← nat x) (← natsIn gen) (← (← list fresh).mapM natsIn) (← (← list cases).mapM proofIn)
  | .list [.atom "boolCases", t, d, pt, pf] => return .boolCases (← termIn t) (← derivIn d) (← proofIn pt) (← proofIn pf)
  | .list [.atom "induct", m, k, gen, d, body] =>
    return .induct (← termIn m) (← nat k) (← natsIn gen) (← derivIn d) (← proofIn body)
  | .list [.atom "name", t, z, d, body] => return .name (← termIn t) (← nat z) (← derivIn d) (← proofIn body)
  | .list [.atom "theory", k, sh] => return .theory (← nat k) (← shapeIn sh)
  | .list [.atom "lemma", vars, hyps, goal, pL, body] =>
    return .lemma ⟨← varsIn vars, ← (← list hyps).mapM atomIn, ← atomIn goal⟩ (← proofIn pL) (← proofIn body)
  | e => .error s!"not a proof: {e.render.take 80}"

-- reading back, each list object of the text read once: a subtree `(@ i)` names is one object
-- however often it is named, and read as one it stays one derivation
structure InState where
  derivs : Std.HashMap USize Deriv := {}
  terms : Std.HashMap USize Term := {}

unsafe def memoInU {α : Type} (e : SExp) (table : InState → Std.HashMap USize α) (store : InState → α → InState)
    (f : Unit → StateT InState (Except String) α) : StateT InState (Except String) α := do
  match (table (← get))[ptrAddrUnsafe e]? with
  | some x => pure x
  | none =>
    let x ← f ()
    modify fun st => store st x
    pure x

unsafe def termInU (e : SExp) : StateT InState (Except String) Term :=
  memoInU e (·.terms) (fun st t => { st with terms := st.terms.insert (ptrAddrUnsafe e) t }) fun _ => term e

unsafe def atomInU : SExp → StateT InState (Except String) Atom
  | .list [.atom "defined", t] => return .defined (← termInU t)
  | .list [.atom "same", t, u] => return .same (← termInU t) (← termInU u)
  | e => throw s!"not an atom: {e.render.take 80}"

mutual
unsafe def derivInU (e : SExp) : StateT InState (Except String) Deriv := memoInU e (·.derivs) (fun st d => { st with derivs := st.derivs.insert (ptrAddrUnsafe e) d }) fun _ => match e with
  | .list [.atom "hyp", i] => return .hyp (← nat i)
  | .list [.atom "lemma", k, args, defs, prems] =>
    return .lemma (← nat k) (← (← list args).mapM termInU) (← (← list defs).mapM derivInU) (← (← list prems).mapM derivInU)
  | .list [.atom "refl", t] => return .refl (← termInU t)
  | .list [.atom "symm", d] => return .symm (← derivInU d)
  | .list [.atom "trans", a, b] => return .trans (← derivInU a) (← derivInU b)
  | .list [.atom "definedOfSame", a, b] => return .definedOfSame (← derivInU a) (← derivInU b)
  | .list [.atom "rewrite", z, t, a, b] => return .rewrite (← nat z) (← atomInU t) (← derivInU a) (← derivInU b)
  | .list [.atom "compute", t, u, f] => return .compute (← termInU t) (← termInU u) (← nat f)
  | .list [.atom "computeDefined", t, f] => return .computeDefined (← termInU t) (← nat f)
  | .list [.atom "leaf", t] => return .leaf (← termInU t)
  | .list [.atom "ctorDefined", d, c, args, defs] =>
    return .ctorDefined (← nat d) (← nat c) (← (← list args).mapM termInU) (← (← list defs).mapM derivInU)
  | .list [.atom "opaqueDefined", fn, t, args, defs] =>
    return .opaqueDefined (← nat fn) (← ty t) (← (← list args).mapM termInU) (← (← list defs).mapM derivInU)
  | .list [.atom "strict", d, i] => return .strict (← derivInU d) (← nat i)
  | .list [.atom "unfold", fn, t, args, defs] =>
    return .unfold (← nat fn) (← ty t) (← (← list args).mapM termInU) (← (← list defs).mapM derivInU)
  | .list [.atom "matchCtor", t, d, c, args, arms, defs] =>
    return .matchCtor (← ty t) (← nat d) (← nat c) (← (← list args).mapM termInU) (← (← list arms).mapM termInU)
      (← (← list defs).mapM derivInU)
  | .list [.atom "iteTrue", c, t, e, d] => return .iteTrue (← termInU c) (← termInU t) (← termInU e) (← derivInU d)
  | .list [.atom "iteFalse", c, t, e, d] => return .iteFalse (← termInU c) (← termInU t) (← termInU e) (← derivInU d)
  | .list [.atom "eqTrue", d] => return .eqTrue (← derivInU d)
  | .list [.atom "eqRefl", t, a, d] => return .eqRefl (← ty t) (← ty a) (← derivInU d)
  | .list [.atom "opDefined", t, defs, guards] =>
    return .opDefined (← termInU t) (← (← list defs).mapM derivInU) (← (← list guards).mapM derivInU)
  | .list [.atom "iteDefined", c, t, e, dc, dt, de] =>
    return .iteDefined (← termInU c) (← termInU t) (← termInU e) (← derivInU dc) (← derivInU dt) (← derivInU de)
  | .list [.atom "remBelow", t, d, dPos] => return .remBelow (← termInU t) (← derivInU d) (← derivInU dPos)
  | .list [.atom "divParts", a, t, c, d, k] => return .divParts (← termInU a) (← ty t) (← nat c) (← derivInU d) (← nat k)
  | .list [.atom "sdivParts", a, t, c, d, k] => return .sdivParts (← termInU a) (← ty t) (← nat c) (← derivInU d) (← nat k)
  | .list [.atom "shiftAs", t, d] => return .shiftAs (← termInU t) (← derivInU d)
  | .list [.atom "sshrParts", a, t, k, d, j] => return .sshrParts (← termInU a) (← ty t) (← nat k) (← derivInU d) (← nat j)
  | .list [.atom "zeroDiv", t, d] => return .zeroDiv (← termInU t) (← derivInU d)
  | .list [.atom "notNot", t, d] => return .notNot (← termInU t) (← derivInU d)
  | .list [.atom "bvDecide", hs, goal, d, cert] => return .bvDecide (← natsIn hs) (← termInU goal) (← derivInU d) (← str cert)
  | .list [.atom "bvAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .bvAtoms (← (← list prems).mapM derivInU) (← natsIn zs) (← (← list atoms).mapM termInU) (← (← list dAtoms).mapM derivInU)
      (← (← list templates).mapM termInU) (← termInU goal) (← derivInU d) (← str cert)
  | .list [.atom "linAtoms", prems, zs, atoms, dAtoms, templates, goal, d, cert] =>
    return .linAtoms (← (← list prems).mapM derivInU) (← natsIn zs) (← (← list atoms).mapM termInU) (← (← list dAtoms).mapM derivInU)
      (← (← list templates).mapM termInU) (← termInU goal) (← derivInU d) (← linCertIn cert)
  | .list [.atom "ring", w, t, u, dt, du] => return .ring (← nat w) (← termInU t) (← termInU u) (← derivInU dt) (← derivInU du)
  | .list [.atom "fieldDefined", d, i] => return .fieldDefined (← derivInU d) (← nat i)
  | .list [.atom "matchDefined", t, s, arms, d, defs] =>
    return .matchDefined (← ty t) (← termInU s) (← (← list arms).mapM termInU) (← derivInU d) (← (← list defs).mapM derivInU)
  | .list [.atom "andElim", d, .atom "true"] => return .andElim (← derivInU d) true
  | .list [.atom "andElim", d, .atom "false"] => return .andElim (← derivInU d) false
  | .list [.atom "ref", i] => return .ref (← nat i)
  | .list [.atom "lets", ds, body] => return .lets (← (← list ds).mapM derivInU) (← derivInU body)
  | e => throw s!"not a derivation: {e.render.take 80}"

unsafe def proofInU : SExp → StateT InState (Except String) Proof
  | .list [.atom "shared", .list defs, body] => do
    proofInU (← unshare (← sharedDefs defs #[]) body)
  | .list [.atom "close", d] => return .close (← derivInU d)
  | .list [.atom "cut", a, d, p] => return .cut (← atomInU a) (← derivInU d) (← proofInU p)
  | .list [.atom "split", x, gen, fresh, cases] =>
    return .split (← nat x) (← natsIn gen) (← ((← list fresh).mapM natsIn : Except String (List (List Nat)))) (← (← list cases).mapM proofInU)
  | .list [.atom "boolCases", t, d, pt, pf] => return .boolCases (← termInU t) (← derivInU d) (← proofInU pt) (← proofInU pf)
  | .list [.atom "induct", m, k, gen, d, body] =>
    return .induct (← termInU m) (← nat k) (← natsIn gen) (← derivInU d) (← proofInU body)
  | .list [.atom "name", t, z, d, body] => return .name (← termInU t) (← nat z) (← derivInU d) (← proofInU body)
  | .list [.atom "theory", k, sh] => return .theory (← nat k) (← shapeIn sh)
  | .list [.atom "lemma", vars, hyps, goal, pL, body] => do
    let vars ← varsIn vars
    let hyps ← (← list hyps).mapM atomInU
    let goal ← atomInU goal
    return .lemma ⟨vars, hyps, goal⟩ (← proofInU pL) (← proofInU body)
  | e => throw s!"not a proof: {e.render.take 80}"
end

unsafe def certificateInUnsafe (e : SExp) : Except String Proof := (proofInU e).run' {}

-- a certificate's text read back into the graph it was written from
@[implemented_by certificateInUnsafe]
def certificateIn (e : SExp) : Except String Proof := proofIn e

end EchoKernel.Wire
