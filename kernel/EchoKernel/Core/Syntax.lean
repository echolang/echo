/-
Echo Core: what a law and the functions it reaches are, once echoc's translator has read them.

a match arm reads its constructor's fields as `field depth index`: `depth` counts the matches between
the reference and the one that bound it. a de Bruijn reference cannot be captured, so substituting a
term for a variable never has to rename anything

an operator carries its operand's sort, so evaluation never reads a subterm's type and a
substitution cannot change what an operator does
-/

namespace EchoKernel

-- what a term ranges over. `Sort` is taken
inductive Ty where
  | bool
  | int (bits : Nat) (signed : Bool)
  | data (datatype : Nat)
  deriving DecidableEq, Repr, Inhabited

def Ty.width : Ty → Nat
  | .int bits _ => bits
  | _ => 0

def Ty.signed : Ty → Bool
  | .int _ signed => signed
  | _ => false

-- `&&` and `||` are not here: they arrive as an `ite`, which short-circuits by construction
inductive Op where
  | add | sub | mul | neg
  | bitAnd | bitOr | bitXor | bitNot
  | div | rem | shl | shr
  | cast | eq | lt | le
  | not
  deriving DecidableEq, Repr, Inhabited

inductive Term where
  | var (id : Nat) (ty : Ty)
  | field (depth : Nat) (index : Nat) (ty : Ty)
  | int (ty : Ty) (bits : Nat)
  | bool (value : Bool)
  | ctor (datatype : Nat) (index : Nat) (args : List Term)
  | app (fn : Nat) (ty : Ty) (args : List Term)
  | «match» (ty : Ty) (subject : Term) (arms : List Term)
  | ite (cond thenTerm elseTerm : Term)
  | un (op : Op) (ty argTy : Ty) (arg : Term)
  | bin (op : Op) (ty argTy : Ty) (lhs rhs : Term)
  -- has no value
  | stop (ty : Ty)
  deriving Repr, Inhabited

structure Constructor where
  name : String
  fields : List Ty
  deriving Repr, Inhabited

-- free: an enum is its cases, a struct is one constructor
structure Datatype where
  name : String
  ctors : List Constructor
  deriving Repr, Inhabited

-- a function without a body is opaque: an intrinsic only the program's axioms say anything about
structure Function where
  name : String
  params : List (Nat × Ty)
  result : Ty
  body : Option Term
  deriving Repr, Inhabited

structure Program where
  datatypes : List Datatype
  functions : List Function
  deriving Repr, Inhabited

def Program.ctorFields? (P : Program) (datatype ctor : Nat) : Option (List Ty) :=
  (P.datatypes[datatype]? >>= fun d => d.ctors[ctor]?).map (·.fields)

end EchoKernel
