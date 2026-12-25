import EchoKernel.Logic.Check
import EchoKernel.Logic.InstanceDefs

/-
the statement as echoc writes it: one s-expression per line, read here into Core. this reader is
trusted - a misread statement is a different law - so it is small, and refuses anything it does not
know rather than guessing

  (echo-core 1)
  (data NAME (NAME TY...)...)                     one per datatype, its index its position
  (fn NAME ((ID TY)...) TY TERM)                  a defined function, its index its position
  (fn NAME ((ID TY)...) TY opaque)                an intrinsic only the axioms describe
  (axiom NAME ((ID TY)...) (TERM...) TERM)
  (law NAME ((ID TY)...) (TERM...) TERM HINT)     a hint is read by the builder, never trusted
  (law NAME ((ID TY)...) (TERM...) TERM HINT (assume (((ID TY)...) (TERM...) TERM)...))
                                                  the same, holding wherever each assumption does
  (instance NAME J ((ID TY)...) (TERM...) TERM (map ((D TY)...) ((D D)...) ((FN FN)...) ((TY ID (TERM...))...)))
                                                  law line J, a generic one, read at a type: each
                                                  carrier's sort, each datatype and function over
                                                  carriers and the one standing for it, what a
                                                  value of an instance sort is handed with, over
                                                  variable ID (the last list may be left out), and
                                                  the instance as stated

  TY    b | (i WIDTH s) | (i WIDTH u) | (d INDEX)
  TERM  (v ID TY) | (f DEPTH INDEX TY) | (n TY BITS) | true | false | (c D C TERM...)
        | (a FN TY TERM...) | (m TY TERM ARM...) | (if TERM TERM TERM)
        | (u OP TY TY TERM) | (o OP TY TY TERM TERM) | (stop TY)

  (shared (DEF...) ENTRY)                         any line: ENTRY with each (@ I) read as DEF I
-/

namespace EchoKernel.Wire

inductive SExp where
  | atom (s : String)
  | str (s : String)
  | list (xs : List SExp)
  deriving Repr, Inhabited, BEq

partial def SExp.render : SExp → String
  | .atom s => s
  | .str s => "\"" ++ String.ofList (s.toList.foldr (fun c acc =>
      (if c == '"' || c == '\\' then ['\\', c] else if c == '\n' then ['\\', 'n'] else [c]) ++ acc) []) ++ "\""
  | .list xs => "(" ++ " ".intercalate (xs.map SExp.render) ++ ")"

-- the characters of one line, read into its s-expressions. a string's line breaks are written `\n`
partial def readMany (cs : List Char) (acc : List SExp) : Except String (List SExp × List Char) :=
  match cs with
  | [] => .ok (acc.reverse, [])
  | c :: rest =>
    if c == ' ' || c == '\t' || c == '\n' || c == '\r' then readMany rest acc
    else if c == ')' then .ok (acc.reverse, rest)
    else if c == '(' then do
      let (xs, rest) ← readMany rest []
      readMany rest (.list xs :: acc)
    else if c == '"' then do
      let (s, rest) ← readString rest []
      readMany rest (.str s :: acc)
    else
      let word := cs.takeWhile fun c => !(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '(' || c == ')' || c == '"')
      readMany (cs.drop word.length) (.atom (String.ofList word) :: acc)
where
  readString : List Char → List Char → Except String (String × List Char)
    | [], _ => .error "an unterminated string"
    | '"' :: rest, acc => .ok (String.ofList acc.reverse, rest)
    | '\\' :: 'n' :: rest, acc => readString rest ('\n' :: acc)
    | '\\' :: c :: rest, acc => readString rest (c :: acc)
    | c :: rest, acc => readString rest (c :: acc)

def read (s : String) : Except String (List SExp) := do
  let (xs, rest) ← readMany s.toList []
  if rest.isEmpty then .ok xs else .error "a closing parenthesis too many"

def nat : SExp → Except String Nat
  | .atom s => match s.toNat? with
    | some n => .ok n
    | none => .error s!"expected a number, got {s}"
  | e => .error s!"expected a number, got {e.render}"

def str : SExp → Except String String
  | .str s => .ok s
  | e => .error s!"expected a string, got {e.render}"

def ty : SExp → Except String Ty
  | .atom "b" => .ok .bool
  | .list [.atom "i", w, .atom "s"] => return .int (← nat w) true
  | .list [.atom "i", w, .atom "u"] => return .int (← nat w) false
  | .list [.atom "d", d] => return .data (← nat d)
  | e => .error s!"not a sort: {e.render}"

def op : String → Except String Op
  | "add" => .ok .add | "sub" => .ok .sub | "mul" => .ok .mul | "neg" => .ok .neg
  | "and" => .ok .bitAnd | "or" => .ok .bitOr | "xor" => .ok .bitXor | "not" => .ok .bitNot
  | "div" => .ok .div | "rem" => .ok .rem | "shl" => .ok .shl | "shr" => .ok .shr
  | "cast" => .ok .cast | "eq" => .ok .eq | "lt" => .ok .lt | "le" => .ok .le
  | "lnot" => .ok .not
  | s => .error s!"not an operator: {s}"

def opName : Op → String
  | .add => "add" | .sub => "sub" | .mul => "mul" | .neg => "neg"
  | .bitAnd => "and" | .bitOr => "or" | .bitXor => "xor" | .bitNot => "not"
  | .div => "div" | .rem => "rem" | .shl => "shl" | .shr => "shr"
  | .cast => "cast" | .eq => "eq" | .lt => "lt" | .le => "le" | .not => "lnot"

partial def term : SExp → Except String Term
  | .atom "true" => .ok (.bool true)
  | .atom "false" => .ok (.bool false)
  | .list (.atom "v" :: [i, t]) => return .var (← nat i) (← ty t)
  | .list (.atom "f" :: [d, i, t]) => return .field (← nat d) (← nat i) (← ty t)
  | .list (.atom "n" :: [t, b]) => return .int (← ty t) (← nat b)
  | .list (.atom "c" :: d :: c :: args) => return .ctor (← nat d) (← nat c) (← args.mapM term)
  | .list (.atom "a" :: f :: t :: args) => return .app (← nat f) (← ty t) (← args.mapM term)
  | .list (.atom "m" :: t :: s :: arms) => return .match (← ty t) (← term s) (← arms.mapM term)
  | .list [.atom "if", c, t, e] => return .ite (← term c) (← term t) (← term e)
  | .list [.atom "u", .atom o, t, a, x] => return .un (← op o) (← ty t) (← ty a) (← term x)
  | .list [.atom "o", .atom o, t, a, x, y] => return .bin (← op o) (← ty t) (← ty a) (← term x) (← term y)
  | .list [.atom "stop", t] => return .stop (← ty t)
  | e => .error s!"not a term: {e.render}"

def param : SExp → Except String (Nat × Ty)
  | .list [i, t] => return (← nat i, ← ty t)
  | e => .error s!"not a parameter: {e.render}"

def list : SExp → Except String (List SExp)
  | .list xs => .ok xs
  | e => .error s!"expected a list, got {e.render}"

structure NamedLaw where
  name : String
  law : Law
  hint : SExp := .atom "done"
  deriving Inhabited

-- a generic law line read at a type
structure NamedInstance where
  name : String
  line : Nat
  map : InstMap
  stated : Law
  deriving Inhabited

structure Problem where
  program : Program := { datatypes := [], functions := [] }
  axioms : List NamedLaw := []
  laws : List NamedLaw := []
  instances : List NamedInstance := []
  deriving Inhabited

def law (name : SExp) (params premises claim : SExp) : Except String (String × Law) := do
  return (← str name, {
    params := ← (← list params).mapM param
    premises := ← (← list premises).mapM term
    claim := ← term claim })

-- one law a generic law's proof may use, over its own parameters
def assumption : SExp → Except String (List (Nat × Ty) × List Term × Term)
  | .list [params, premises, claim] => do
    let (_, l) ← law (.str "assumed") params premises claim
    return (l.params, l.premises, l.claim)
  | e => .error s!"not an assumption: {(e.render.take 80)}"

def pair (first : SExp → Except String α) (second : SExp → Except String β) : SExp → Except String (α × β)
  | .list [a, b] => return (← first a, ← second b)
  | e => .error s!"not a pair: {(e.render.take 80)}"

-- which sort stands for each carrier, which datatype and function for each over carriers
-- and the premises each handed sort is read with, its handed value left for the builder to find
def instMap : SExp → Except String InstMap
  | .list [.atom "map", carriers, sorts, fns] => return {
      carriers := ← (← list carriers).mapM (pair nat ty)
      sorts := ← (← list sorts).mapM (pair nat nat)
      fns := ← (← list fns).mapM (pair nat nat) }
  | .list [.atom "map", carriers, sorts, fns, handed] => return {
      carriers := ← (← list carriers).mapM (pair nat ty)
      sorts := ← (← list sorts).mapM (pair nat nat)
      fns := ← (← list fns).mapM (pair nat nat)
      handed := ← (← list handed).mapM fun
        | .list [τ, z, ps] => do return (← ty τ, ← nat z, ← (← list ps).mapM term, .bool false)
        | e => .error s!"not a handed sort: {(e.render.take 80)}" }
  | e => .error s!"not a map: {(e.render.take 80)}"

def ctor : SExp → Except String Constructor
  | .list (n :: fields) => return { name := ← str n, fields := ← fields.mapM ty }
  | e => .error s!"not a constructor: {e.render}"

def entry (p : Problem) : SExp → Except String Problem
  | .list [.atom "echo-core", .atom "1"] => .ok p
  -- of a datatype with no values everything holds, and no program has one
  | .list [.atom "data", n] => do .error s!"the datatype {← str n} has no constructors"
  | .list (.atom "data" :: n :: ctors) => do
    let d : Datatype := { name := ← str n, ctors := ← ctors.mapM ctor }
    return { p with program := { p.program with datatypes := p.program.datatypes ++ [d] } }
  | .list [.atom "fn", n, params, result, body] => do
    let body ← match body with
      | .atom "opaque" => pure none
      | b => some <$> term b
    let F : Function := { name := ← str n, params := ← (← list params).mapM param, result := ← ty result, body }
    return { p with program := { p.program with functions := p.program.functions ++ [F] } }
  | .list [.atom "axiom", n, params, premises, claim] => do
    let (name, l) ← law n params premises claim
    return { p with axioms := p.axioms ++ [{ name, law := l }] }
  | .list [.atom "law", n, params, premises, claim, hint] => do
    let (name, l) ← law n params premises claim
    return { p with laws := p.laws ++ [{ name, law := l, hint }] }
  | .list [.atom "law", n, params, premises, claim, hint, .list (.atom "assume" :: assumed)] => do
    let (name, l) ← law n params premises claim
    let assumes ← assumed.mapM assumption
    return { p with laws := p.laws ++ [{ name, law := { l with assumes }, hint }] }
  | .list [.atom "instance", n, j, params, premises, claim, m] => do
    let (name, l) ← law n params premises claim
    return { p with instances := p.instances ++ [{ name, line := ← nat j, map := ← instMap m, stated := l }] }
  | e => .error s!"not an entry: {(e.render.take 80)}"

-- a value written once and named where it is used again: `(shared (DEF...) ENTRY)` means ENTRY with
-- each `(@ i)` read as DEF number i, a definition naming only those before it. a line means its
-- expansion and nothing else, so sharing changes how much is written, never what is stated
mutual
def unshare (defs : Array SExp) : SExp → Except String SExp
  | .list [.atom "@", i] => do
    let i ← nat i
    match defs[i]? with
    | some d => .ok d
    | none => .error s!"a shared value read before it is defined: {i}"
  | .list xs => return .list (← unshareList defs xs)
  | e => .ok e

def unshareList (defs : Array SExp) : List SExp → Except String (List SExp)
  | [] => .ok []
  | x :: xs => return (← unshare defs x) :: (← unshareList defs xs)
end

-- the definitions of a shared line, each read against those before it
def sharedDefs : List SExp → Array SExp → Except String (Array SExp)
  | [], acc => .ok acc
  | d :: ds, acc => do sharedDefs ds (acc.push (← unshare acc d))

-- one line's entry, a shared one expanded
def expand : SExp → Except String SExp
  | .list [.atom "shared", .list defs, body] => do unshare (← sharedDefs defs #[]) body
  | e => .ok e

-- a line with no reference to a shared value reads as it always did: sharing only adds lines
mutual
def SExp.noRefs : SExp → Bool
  | .list [.atom "@", _] => false
  | .list xs => SExp.noRefsList xs
  | _ => true

def SExp.noRefsList : List SExp → Bool
  | [] => true
  | x :: xs => x.noRefs && SExp.noRefsList xs
end

mutual
theorem unshare_noRefs (defs : Array SExp) : ∀ (e : SExp), e.noRefs = true → unshare defs e = .ok e
  | .atom s, _ => by simp [unshare]
  | .str s, _ => by simp [unshare]
  | .list xs, h => by
    match xs with
    | [.atom "@", i] => simp [SExp.noRefs] at h
    | [] => simp [unshare, unshareList]; rfl
    | x :: rest =>
      have hl : SExp.noRefsList (x :: rest) = true := by
        unfold SExp.noRefs at h; split at h <;> simp_all
      have := unshareList_noRefs defs (x :: rest) hl
      unfold unshare
      split
      · rename_i heq
        cases heq
        simp [SExp.noRefs] at h
      · rename_i heq
        cases heq
        simp [this]; rfl
      · rfl

theorem unshareList_noRefs (defs : Array SExp) : ∀ (xs : List SExp), SExp.noRefsList xs = true → unshareList defs xs = .ok xs
  | [], _ => by simp [unshareList]
  | x :: xs, h => by
    simp [SExp.noRefsList] at h
    simp [unshareList, unshare_noRefs defs x h.1, unshareList_noRefs defs xs h.2]
    rfl
end

theorem expand_plain (e : SExp) (h : ∀ defs body, e ≠ .list [.atom "shared", .list defs, body]) :
    expand e = .ok e := by
  unfold expand
  split
  · rename_i defs body; exact absurd rfl (h defs body)
  · rfl

-- the whole problem. the version line comes first, so a file of another format is never half read
def problem (text : String) : Except String Problem := do
  let lines := (text.splitOn "\n").filter (fun l => !l.all (fun c => c == ' ' || c == '\r' || c == '\t'))
  match lines with
  | [] => .error "an empty statement"
  | first :: _ =>
    if !(match read first with | .ok [.list [.atom "echo-core", .atom "1"]] => true | _ => false) then .error "not an echo-core 1 statement" else
    lines.foldlM (fun p line => do
      match ← read line with
      | [e] => entry p (← expand e)
      | _ => .error s!"one s-expression per line: {String.ofList (line.toList.take 80)}") {}

-- the same terms written back, for a certificate and for a message
def tyOut : Ty → SExp
  | .bool => .atom "b"
  | .int w s => .list [.atom "i", .atom (toString w), .atom (if s then "s" else "u")]
  | .data d => .list [.atom "d", .atom (toString d)]

partial def termOut : Term → SExp
  | .var i t => .list [.atom "v", .atom (toString i), tyOut t]
  | .field d i t => .list [.atom "f", .atom (toString d), .atom (toString i), tyOut t]
  | .int t b => .list [.atom "n", tyOut t, .atom (toString b)]
  | .bool b => .atom (if b then "true" else "false")
  | .ctor d c args => .list (.atom "c" :: .atom (toString d) :: .atom (toString c) :: args.map termOut)
  | .app f t args => .list (.atom "a" :: .atom (toString f) :: tyOut t :: args.map termOut)
  | .match t s arms => .list (.atom "m" :: tyOut t :: termOut s :: arms.map termOut)
  | .ite c t e => .list [.atom "if", termOut c, termOut t, termOut e]
  | .un o t a x => .list [.atom "u", .atom (opName o), tyOut t, tyOut a, termOut x]
  | .bin o t a x y => .list [.atom "o", .atom (opName o), tyOut t, tyOut a, termOut x, termOut y]
  | .stop t => .list [.atom "stop", tyOut t]

end EchoKernel.Wire
