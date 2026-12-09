import EchoKernel.Core.Typing

/-
linear arithmetic over unsigned integers, without bit-blasting. a comparison of sums at an unsigned
sort reads as one of integers wherever both sides lie inside the sort: `+ - *` wrap, but a value
is always the integer reading modulo 2^w, so inside `[0, 2^w)` it is that reading itself.

so the rule keeps a list of facts `L ≤ 0` over the integer variables, starting from each one's
bounds. a hypothesis joins it only once the certificate has shown, from the facts already there,
that both of its sides lie inside the sort: that is what "cannot wrap" means, and it is checked
rather than assumed. each step is a nonnegative integer combination of known facts, a Farkas
certificate with the integer rounding a strict comparison gets: `Σ λ·L ≤ 0` over integers. a
hypothesis that holds two ways, `a ≠ b` being `a < b` or `a > b`, splits the facts in two, and each
branch is certified on its own. the goal holds where each way of it being false combines to `1 ≤ 0`.

the certificate is the builder's. nothing here searches
-/

namespace EchoKernel

-- `Σ coefs[j] * x_j + const`, `x_j` the j-th variable a step reads; a missing coefficient is zero
structure Lin where
  coefs : List Int
  const : Int
  deriving Repr, Inhabited

def addCoefs : List Int → List Int → List Int
  | [], ys => ys
  | xs, [] => xs
  | x :: xs, y :: ys => (x + y) :: addCoefs xs ys

def Lin.add (a b : Lin) : Lin := ⟨addCoefs a.coefs b.coefs, a.const + b.const⟩
def Lin.scale (c : Int) (a : Lin) : Lin := ⟨a.coefs.map (c * ·), c * a.const⟩
def Lin.lit (n : Int) : Lin := ⟨[], n⟩
def Lin.unit (j : Nat) : Lin := ⟨List.replicate j 0 ++ [1], 0⟩
def Lin.sub (a b : Lin) : Lin := a.add (b.scale (-1))

-- two coefficient lists that agree, a missing coefficient being zero
def coefsEq : List Int → List Int → Bool
  | [], ys => ys.all (· == 0)
  | x :: xs, [] => x == 0 && coefsEq xs []
  | x :: xs, y :: ys => x == y && coefsEq xs ys

def dot : List Int → List Int → Int
  | v :: vs, c :: cs => v * c + dot vs cs
  | _, _ => 0

def Lin.eval (vals : List Int) (a : Lin) : Int := dot vals a.coefs + a.const

def varIndex : List Nat → Nat → Option Nat
  | [], _ => none
  | x :: xs, i => if x = i then some 0 else (varIndex xs i).map (· + 1)

-- a term of width `w` as a sum: variables of `xs`, literals, `+`, `-`, negation, and a product with a literal
def linTerm (Γ : Ctx) (xs : List Nat) (w : Nat) : Term → Option Lin
  | .var i (.int w' s) =>
    if Γ i = some (.int w' s) ∧ w' = w then (varIndex xs i).map Lin.unit else none
  | .int (.int w' _) n => if w' = w then some (Lin.lit (n % 2 ^ w : Nat)) else none
  | .bin op (.int w' _) (.int w'' _) a b =>
    if w' = w ∧ w'' = w then
      match op with
      | .add =>
        match linTerm Γ xs w a, linTerm Γ xs w b with
        | some A, some B => some (A.add B)
        | _, _ => none
      | .sub =>
        match linTerm Γ xs w a, linTerm Γ xs w b with
        | some A, some B => some (A.sub B)
        | _, _ => none
      | .mul =>
        match a, b with
        | .int (.int w''' _) c, _ => if w''' = w then (linTerm Γ xs w b).map (Lin.scale (c % 2 ^ w : Nat)) else none
        | _, .int (.int w''' _) c => if w''' = w then (linTerm Γ xs w a).map (Lin.scale (c % 2 ^ w : Nat)) else none
        | _, _ => none
      | _ => none
    else none
  | .un .neg (.int w' _) (.int w'' _) a =>
    if w' = w ∧ w'' = w then (linTerm Γ xs w a).map (Lin.scale (-1)) else none
  | _ => none

inductive Rel where
  | le | lt | eq
  deriving DecidableEq, Repr, Inhabited

-- what a boolean template says, at an unsigned width: `a ⋈ b`, or where `pos` is false its negation
structure Cmp where
  w : Nat
  a : Lin
  b : Lin
  rel : Rel
  pos : Bool

def relOf : Op → Option Rel
  | .le => some .le
  | .lt => some .lt
  | .eq => some .eq
  | _ => none

def linRel (Γ : Ctx) (xs : List Nat) (pos : Bool) : Term → Option Cmp
  | .bin op .bool (.int w false) a b =>
    match relOf op, linTerm Γ xs w a, linTerm Γ xs w b with
    | some rel, some A, some B => some ⟨w, A, B, rel, pos⟩
    | _, _, _ => none
  | _ => none

def linCmp (Γ : Ctx) (xs : List Nat) : Term → Option Cmp
  | .un .not .bool .bool p => linRel Γ xs false p
  | p => linRel Γ xs true p

-- the ways a comparison can hold, each a list of facts `L ≤ 0`
def relFacts (A B : Lin) : Rel → Bool → List (List Lin)
  | .le, true => [[A.sub B]]
  | .lt, true => [[(A.sub B).add (Lin.lit 1)]]
  | .eq, true => [[A.sub B, B.sub A]]
  | .le, false => [[(B.sub A).add (Lin.lit 1)]]
  | .lt, false => [[B.sub A]]
  | .eq, false => [[(A.sub B).add (Lin.lit 1)], [(B.sub A).add (Lin.lit 1)]]

def combine : List Lin → List Nat → Lin
  | k :: ks, l :: ls => (k.scale l).add (combine ks ls)
  | _, _ => Lin.lit 0

-- `T ≤ 0` from the facts: `Σ λ·K` is `μ·T` but for a constant that integer rounding lets go
def derives (K : List Lin) (lams : List Nat) (mu : Nat) (T : Lin) : Bool :=
  let C := combine K lams
  coefsEq C.coefs (T.scale mu).coefs && decide ((mu : Int) * T.const - mu + 1 ≤ C.const)

-- the facts cannot all hold: `Σ λ·K` is a positive constant
def linRefutes (K : List Lin) (lams : List Nat) : Bool :=
  let C := combine K lams
  coefsEq C.coefs [] && decide (1 ≤ C.const)

structure LinCombo where
  lams : List Nat
  mu : Nat
  deriving Repr, Inhabited

-- that one side of a comparison lies inside its sort, below and above
structure LinSide where
  lo : LinCombo
  hi : LinCombo
  deriving Repr, Inhabited

def Lin.top (w : Nat) : Lin := Lin.lit (-((2 ^ w : Nat) - 1 : Nat))

def sideOk (K : List Lin) (w : Nat) (A : Lin) (s : LinSide) : Bool :=
  derives K s.lo.lams s.lo.mu (A.scale (-1)) && derives K s.hi.lams s.hi.mu (A.add (Lin.top w))

-- a certificate, read from the bounds down: a template is taken in once both its sides are shown
-- inside the sort, with one branch per way it can hold, and a branch ends at the goal's two sides
-- and one refutation per way the goal could be false
inductive LinCert where
  | close (goal : List LinSide) (refutations : List (List Nat))
  | take (t : Nat) (sa sb : LinSide) (next : LinCert)
  | split (t : Nat) (sa sb : LinSide) (left right : LinCert)
  deriving Repr, Inhabited

-- each variable of `xs` lies inside its unsigned sort
def linBounds (Γ : Ctx) : List Nat → Nat → Option (List Lin)
  | [], _ => some []
  | i :: xs, j =>
    match Γ i, linBounds Γ xs (j + 1) with
    | some (.int w false), some rest => some ((Lin.unit j).scale (-1) :: (Lin.unit j).add (Lin.top w) :: rest)
    | _, _ => none

-- the variables a linear step reads: every unsigned integer one the sequent has
def linVars (vars : List (Nat × Ty)) : List Nat :=
  vars.filterMap fun (i, ty) =>
    match ty with
    | .int _ false => some i
    | _ => none

-- the goal from the facts of one branch
def linClose (Γ : Ctx) (xs : List Nat) (goal : Term) (K : List Lin) (sides : List LinSide)
    (refutations : List (List Nat)) : Bool :=
  match goal with
  | .bool false =>
    match refutations with
    | [r] => linRefutes K r
    | _ => false
  | _ =>
    match linCmp Γ xs goal, sides with
    | some c, [sa, sb] =>
      let alts := relFacts c.a c.b c.rel (!c.pos)
      sideOk K c.w c.a sa && sideOk K c.w c.b sb && alts.length == refutations.length &&
        (alts.zip refutations).all fun (alt, r) => linRefutes (K ++ alt) r
    | _, _ => false

def linTree (Γ : Ctx) (xs : List Nat) (templates : List Term) (goal : Term) : List Lin → LinCert → Bool
  | K, .close sides refutations => linClose Γ xs goal K sides refutations
  | K, .take t sa sb next =>
    match templates[t]? with
    -- a template that is `false` and holds: the branch cannot happen
    | some (.bool false) => true
    | p =>
      match p >>= linCmp Γ xs with
      | some c =>
        if sideOk K c.w c.a sa && sideOk K c.w c.b sb then
          match relFacts c.a c.b c.rel c.pos with
          | [alt] => linTree Γ xs templates goal (K ++ alt) next
          | _ => false
        else false
      | none => false
  | K, .split t sa sb left right =>
    match templates[t]? >>= linCmp Γ xs with
    | some c =>
      if sideOk K c.w c.a sa && sideOk K c.w c.b sb then
        match relFacts c.a c.b c.rel c.pos with
        | [a1, a2] => linTree Γ xs templates goal (K ++ a1) left && linTree Γ xs templates goal (K ++ a2) right
        | _ => false
      else false
    | none => false

def linCheck (Γ : Ctx) (xs : List Nat) (templates : List Term) (goal : Term) (cert : LinCert) : Bool :=
  match linBounds Γ xs 0 with
  | some K0 => linTree Γ xs templates goal K0 cert
  | none => false

end EchoKernel
