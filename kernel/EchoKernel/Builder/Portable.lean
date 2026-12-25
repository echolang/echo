import EchoKernel.Builder.Cert

/-
a certificate that says what its numbers name, so one program's is read in another: a function, a
datatype and a fact known are numbered by where the statement lists them, which moves with every other
law in it. untrusted like the rest of the builder: a name read wrong is a certificate the checker refuses
-/

namespace EchoKernel.Builder
open EchoKernel EchoKernel.Wire

-- a hash of what each function and datatype of one program is, by its number
structure Names where
  functions : Array UInt64 := #[]
  datatypes : Array UInt64 := #[]
  deriving Inhabited

def Names.ty (N : Names) : Ty → UInt64
  | .data d => mixHash 3 (N.datatypes[d]?.getD 0)
  | t => t.digest

-- a term's hash with each function and datatype read by its own, by the term's digest once met
partial def Names.termM (N : Names) (t : Term) : StateM (Std.HashMap UInt64 UInt64) UInt64 := do
  if let some h := (← get)[t.digest]? then return h
  let all := fun (seed : UInt64) (ts : List Term) => ts.foldlM (fun h a => return mixHash h (← N.termM a)) seed
  let h ← match t with
    | .var i ty => pure (mixHash 1 (mixHash (hash i) (N.ty ty)))
    | .field d i ty => pure (mixHash 2 (mixHash (hash d) (mixHash (hash i) (N.ty ty))))
    | .ctor d c args => all (mixHash 5 (mixHash (N.ty (.data d)) (hash c))) args
    | .app f _ args => all (mixHash 6 (N.functions[f]?.getD 0)) args
    | .match _ x arms => all (mixHash 7 (← N.termM x)) arms
    | .ite c a b => all 8 [c, a, b]
    | .un op ty aty a => all (mixHash 9 (mixHash (hash op.ctorIdx) (mixHash (N.ty ty) (N.ty aty)))) [a]
    | .bin op _ _ a b => all (mixHash 10 (hash op.ctorIdx)) [a, b]
    | .stop ty => pure (mixHash 11 (N.ty ty))
    | t => pure t.digest
  modify (·.insert t.digest h)
  return h

def Names.function (N : Names) (F : Function) : StateM (Std.HashMap UInt64 UInt64) UInt64 := do
  let sorts := F.params.foldl (fun h (i, ty) => mixHash h (mixHash (hash i) (N.ty ty))) (mixHash (hash F.name) (N.ty F.result))
  match F.body with
  | some b => return mixHash sorts (← N.termM b)
  | none => return sorts

-- how deep into what it calls a function is told from another of its name
def k_name_rounds : Nat := 4

-- two alike in all that is read here are told apart by their order
def distinct (hs : Array UInt64) : Array UInt64 :=
  (hs.foldl (fun (out, seen) h =>
    let n := (seen[h]?).getD 0
    (out.push (if n == 0 then h else mixHash h (hash n)), seen.insert h (n + 1)))
    ((#[] : Array UInt64), ({} : Std.HashMap UInt64 Nat))).1

def namesIn (P : Program) : Names := Id.run do
  let mut N : Names := {
    functions := (P.functions.map fun F => hash F.name).toArray
    datatypes := (P.datatypes.map fun D => hash D.name).toArray }
  for _ in [0:k_name_rounds] do
    let fields := fun (D : Datatype) => D.ctors.foldl (fun h C => C.fields.foldl (fun h ty => mixHash h (N.ty ty)) (mixHash h (hash C.name))) (hash D.name)
    let datatypes := P.datatypes.map fields
    let functions := (P.functions.mapM (N.function ·)).run' {}
    N := { functions := functions.toArray, datatypes := datatypes.toArray }
  return { functions := distinct N.functions, datatypes := distinct N.datatypes }

def Names.atomM (N : Names) : Atom → StateM (Std.HashMap UInt64 UInt64) UInt64
  | .defined t => return mixHash 1 (← N.termM t)
  | .same t u => return mixHash 2 (mixHash (← N.termM t) (← N.termM u))

def Names.sequent (N : Names) (s : Sequent) : UInt64 :=
  let vars := s.vars.foldl (fun h (i, ty) => mixHash h (mixHash (hash i) (N.ty ty))) 17
  (s.atoms.foldlM (fun h a => return mixHash h (← N.atomM a)) vars).run' {}

-- where a certificate is written or read: what each number names there, and the number of each name. the
-- facts known to the item it is of come first, a proof's own lemmas numbered after them
structure Naming where
  names : Names := {}
  known : Array UInt64 := #[]
  functionAt : Std.HashMap UInt64 Nat := {}
  datatypeAt : Std.HashMap UInt64 Nat := {}

-- the first of each name
def numbersOf (names : Array UInt64) : Std.HashMap UInt64 Nat :=
  names.zipIdx.foldl (fun out (h, i) => out.insertIfNew h i) {}

def namingIn (P : Program) : Naming :=
  let names := namesIn P
  { names, functionAt := numbersOf names.functions, datatypeAt := numbersOf names.datatypes }

-- what an item states, whatever its program numbers: its sequent under its assumptions
def Naming.claim (N : Naming) (law : Law) : UInt64 :=
  law.assumptions.foldl (fun h A => mixHash h (N.names.sequent A.sequent)) (N.names.sequent law.sequent)

-- a certificate as one line that says what it is of and what its numbers name:
-- `(named CLAIM (functions...) (datatypes...) (facts...) KNOWN PROOF)`, a number and a hash in turn
def Naming.write (N : Naming) (claim : UInt64) (proof : Proof) : String :=
  let (text, used) := certificateNumbered proof
  let table := fun (names : Array UInt64) (ns : List Nat) =>
    "(" ++ " ".intercalate (ns.filterMap fun n => names[n]?.map fun h => s!"{n} {h}") ++ ")"
  s!"(named {claim} {table N.names.functions used.functions} {table N.names.datatypes used.datatypes} {table N.known used.facts} {N.known.size} {text})"

-- each number of a certificate's text read by what it names, a list's first word saying which
partial def renumber (fn data fact : Nat → Nat) (e : SExp) : SExp :=
  let num := fun (f : Nat → Nat) (e : SExp) => match e with
    | .atom a => match a.toNat? with
      | some n => SExp.atom (toString (f n))
      | none => e
    | e => e
  let go := renumber fn data fact
  match e with
  | .list [.atom "d", d] => .list [.atom "d", num data d]
  | .list (.atom "c" :: d :: rest) => .list (.atom "c" :: num data d :: rest.map go)
  | .list (.atom "lemma" :: k@(.atom _) :: rest) => .list (.atom "lemma" :: num fact k :: rest.map go)
  | .list (.atom "matchCtor" :: ty :: d :: rest) => .list (.atom "matchCtor" :: go ty :: num data d :: rest.map go)
  | .list (.atom "ctorDefined" :: d :: rest) => .list (.atom "ctorDefined" :: num data d :: rest.map go)
  | .list (head@(.atom word) :: f :: rest) =>
    if word == "a" || word == "unfold" || word == "opaqueDefined" then .list (head :: num fn f :: rest.map go)
    else .list (head :: go f :: rest.map go)
  | .list xs => .list (xs.map go)
  | e => e

-- a certificate's text read where `N` names things, none where it names what is not there
def Naming.read (N : Naming) (text : String) : Option Proof := do
  let [e] ← (scan text).toOption | none
  match e with
  | .list [.atom "named", _, fns, data, facts, known, body] =>
    let rec pairs : List Nat → List (Nat × UInt64)
      | n :: h :: rest => (n, h.toUInt64) :: pairs rest
      | _ => []
    let known ← (nat known).toOption
    let read := fun (e : SExp) (find : UInt64 → Option Nat) => do
      (pairs (← (natsIn e).toOption)).mapM fun (n, h) => return (n, ← find h)
    let fns ← read fns (N.functionAt[·]?)
    let data ← read data (N.datatypeAt[·]?)
    let facts ← read facts fun h => N.known.findIdx? (· == h)
    let same := fun (table : List (Nat × Nat)) => table.all fun (n, m) => n == m
    if same fns && same data && same facts && known == N.known.size then (certificateIn body).toOption else
    let by_ := fun (table : List (Nat × Nat)) =>
      let table := Std.HashMap.ofList table
      fun (n : Nat) => (table[n]?).getD n
    let fact := by_ facts
    (certificateIn (renumber (by_ fns) (by_ data) (fun n => if n < known then fact n else n - known + N.known.size) body)).toOption
  | e => (certificateIn e).toOption

end EchoKernel.Builder
