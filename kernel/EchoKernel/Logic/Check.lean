import EchoKernel.Logic.Sequent
import EchoKernel.Core.Memo
import EchoKernel.Core.Inhabited
import EchoKernel.Logic.BV
import EchoKernel.Logic.Ring
import EchoKernel.Logic.Linear
import EchoKernel.Logic.Seq

/-
the checker. it finds nothing: a certificate names every step, and each step is checked against the
statement echoc built, never against one the certificate supplies.

`Deriv` derives one atom from the hypotheses, the laws and the local lemmas. `Proof` closes a
sequent: by a derivation, after a cut, by a case split that is also an induction, or by deciding a
boolean
-/

namespace EchoKernel

def Atom.beq : Atom → Atom → Bool
  | .defined t, .defined t' => t.beq t'
  | .same t u, .same t' u' => t.beq t' && u.beq u'
  | _, _ => false

def Atom.beqList : List Atom → List Atom → Bool
  | [], [] => true
  | a :: as, b :: bs => a.beq b && Atom.beqList as bs
  | _, _ => false

-- what a division of an unsigned `a` by a literal `c` relates, each fact a comparison whose sides
-- lie inside the sort, so the linear rule can take it in: the quotient is at most the top's, `c`
-- times it is at most `a`, what is left over is the remainder, and that is below `c`
def divFacts (a : Term) (ty : Ty) (c : Nat) : List Term :=
  let lit := Term.int ty c
  let q := Term.bin .div ty ty a lit
  let r := Term.bin .rem ty ty a lit
  let m := Term.bin .mul ty ty lit q
  [ .bin .le .bool ty q (.int ty ((2 ^ ty.width - 1) / (c % 2 ^ ty.width))),
    .bin .le .bool ty m a,
    .bin .eq .bool ty (.bin .sub ty ty a m) r,
    .bin .lt .bool ty r lit ]

-- a literal that reads as a positive divisor at a signed width: not 0, below the sign bit
def positiveLit (w c : Nat) : Bool := 0 < w && c % 2 ^ w != 0 && 2 * (c % 2 ^ w) < 2 ^ w

-- what is known of a signed dividend: its value only, that it is at least 0, or that it is below
inductive DivKnown where
  | value | nonneg | neg
  deriving DecidableEq, Repr, Inhabited

def DivKnown.of (a : Term) (ty : Ty) (got : Atom) : Option DivKnown :=
  if got.beq (.defined a) then some .value
  else if got.beq (Atom.truth (.bin .le .bool ty (.int ty 0) a)) then some .nonneg
  else if got.beq (Atom.truth (.bin .lt .bool ty a (.int ty 0))) then some .neg
  else none

-- a literal of a signed sort that reads as `-k`
def negLit (ty : Ty) (k : Nat) : Term := .int ty (2 ^ ty.width - k)

-- what a division of a signed `a` by a positive literal `c` relates, truncating toward zero, each
-- fact a comparison whose sides lie inside the sort. from its value alone: the quotient between the
-- lowest's and the top's, and the remainder strictly between `-c` and `c`. from its sign as well:
-- `c` times the quotient lies between zero and `a`, and what is left over is the remainder
def sdivFacts (a : Term) (ty : Ty) (c : Nat) : DivKnown → List Term
  | .value =>
    let h := 2 ^ (ty.width - 1)
    let c' := c % 2 ^ ty.width
    [ .bin .le .bool ty (.bin .div ty ty a (.int ty c)) (.int ty ((h - 1) / c')),
      .bin .le .bool ty (negLit ty (h / c')) (.bin .div ty ty a (.int ty c)),
      .bin .lt .bool ty (.bin .rem ty ty a (.int ty c)) (.int ty c),
      .bin .lt .bool ty (negLit ty c') (.bin .rem ty ty a (.int ty c)) ]
  | .nonneg =>
    let m := Term.bin .mul ty ty (.int ty c) (.bin .div ty ty a (.int ty c))
    [ .bin .le .bool ty (.int ty 0) (.bin .div ty ty a (.int ty c)),
      .bin .le .bool ty m a,
      .bin .eq .bool ty (.bin .sub ty ty a m) (.bin .rem ty ty a (.int ty c)) ]
  | .neg =>
    let m := Term.bin .mul ty ty (.int ty c) (.bin .div ty ty a (.int ty c))
    [ .bin .le .bool ty (.bin .div ty ty a (.int ty c)) (.int ty 0),
      .bin .le .bool ty a m,
      .bin .eq .bool ty (.bin .sub ty ty a m) (.bin .rem ty ty a (.int ty c)) ]

-- what a signed `a >> k` by a literal count below the sign bit relates, rounding toward negative
-- infinity, each fact a comparison whose sides lie inside the sort: the quotient's bounds, and `a`
-- between `2^k` times it and `2^k - 1` more
def sshrFacts (a : Term) (ty : Ty) (k : Nat) : List Term :=
  let w := ty.width
  let q := Term.bin .shr ty ty a (.int ty k)
  let m := Term.bin .mul ty ty (.int ty (2 ^ k)) q
  [ .bin .le .bool ty q (.int ty (2 ^ (w - 1 - k) - 1)),
    .bin .le .bool ty (negLit ty (2 ^ (w - 1 - k))) q,
    .bin .le .bool ty m a,
    .bin .le .bool ty a (.bin .add ty ty m (.int ty (2 ^ k - 1))) ]

-- `m % 2^w + 1` is a power of two below the top, so `& m` keeps the bits a remainder by it keeps
def maskBelowTop (w m : Nat) : Bool :=
  let n := m % 2 ^ w + 1
  2 ^ n.log2 == n && n.log2 < w

-- an unsigned `a >> k`, `a << k` or `a & m` by a literal, as the `/`, `*` or `%` it computes when the
-- count is below the width and the mask is one below a power of two, and an unsigned `a` narrowed to
-- `w` bits, widened back, as `a % 2^w`: the operand, its sort, the equation
def shiftFact : Term → Option (Term × Ty × Term)
  | t@(.un .cast (.int w false) (.int v false) a) =>
    if w < v then
      some (a, .int v false, .bin .eq .bool (.int v false) (.un .cast (.int v false) (.int w false) t)
        (.bin .rem (.int v false) (.int v false) a (.int (.int v false) (2 ^ w))))
    else none
  | .bin .shr (.int w false) aty a (.int lty k) =>
    if aty == .int w false && lty == .int w false && k % 2 ^ w < w then
      some (a, .int w false, .bin .eq .bool (.int w false) (.bin .shr (.int w false) (.int w false) a (.int (.int w false) k))
        (.bin .div (.int w false) (.int w false) a (.int (.int w false) (2 ^ (k % 2 ^ w)))))
    else none
  | .bin .shl (.int w false) aty a (.int lty k) =>
    if aty == .int w false && lty == .int w false && k % 2 ^ w < w then
      some (a, .int w false, .bin .eq .bool (.int w false) (.bin .shl (.int w false) (.int w false) a (.int (.int w false) k))
        (.bin .mul (.int w false) (.int w false) (.int (.int w false) (2 ^ (k % 2 ^ w))) a))
    else none
  | .bin .bitAnd (.int w false) aty a (.int lty m) =>
    if aty == .int w false && lty == .int w false && maskBelowTop w m then
      some (a, .int w false, .bin .eq .bool (.int w false) (.bin .bitAnd (.int w false) (.int w false) a (.int (.int w false) m))
        (.bin .rem (.int w false) (.int w false) a (.int (.int w false) (m % 2 ^ w + 1))))
    else none
  | .bin .bitAnd (.int w false) aty (.int lty m) a =>
    if aty == .int w false && lty == .int w false && maskBelowTop w m then
      some (a, .int w false, .bin .eq .bool (.int w false) (.bin .bitAnd (.int w false) (.int w false) (.int (.int w false) m) a)
        (.bin .rem (.int w false) (.int w false) a (.int (.int w false) (m % 2 ^ w + 1))))
    else none
  | _ => none

inductive Deriv where
  -- the i-th hypothesis
  | hyp (i : Nat)
  -- a law or local lemma at these arguments, one per variable: each defined, each hypothesis shown
  | lemma (k : Nat) (args : List Term) (defs : List Deriv) (prems : List Deriv)
  | refl (t : Term)
  | symm (d : Deriv)
  | trans (d₁ d₂ : Deriv)
  -- same t u, defined u ⊢ defined t
  | definedOfSame (dSame dDef : Deriv)
  -- same a b, template[z := b] ⊢ template[z := a]
  | rewrite (z : Nat) (template : Atom) (dSame d : Deriv)
  -- two closed terms that evaluate to one value
  | compute (t u : Term) (fuel : Nat)
  | computeDefined (t : Term) (fuel : Nat)
  -- a variable or a literal
  | leaf (t : Term)
  | ctorDefined (d c : Nat) (args : List Term) (defs : List Deriv)
  -- defined args ⊢ defined (f(args)) for an f without a body: the program leaves it open, and every
  -- reading of it answers
  | opaqueDefined (fn : Nat) (ty : Ty) (args : List Term) (defs : List Deriv)
  -- defined t ⊢ defined (the i-th operand t evaluates first)
  | strict (d : Deriv) (i : Nat)
  -- defined args ⊢ same (f(args)) (f's body over args)
  | unfold (fn : Nat) (ty : Ty) (args : List Term) (defs : List Deriv)
  -- defined args ⊢ same (match (ctor args) arms) (the arm, reading args)
  | matchCtor (ty : Ty) (d c : Nat) (args : List Term) (arms : List Term) (defs : List Deriv)
  | iteTrue (c t e : Term) (d : Deriv)
  -- d shows `same c false`, or `!c` true
  | iteFalse (c t e : Term) (d : Deriv)
  -- same (a == b) true ⊢ same a b
  | eqTrue (d : Deriv)
  -- defined t ⊢ same (t == t) true
  | eqRefl (ty argTy : Ty) (d : Deriv)
  -- an operator over defined operands, where the guard the kernel builds for it holds
  | opDefined (t : Term) (defs : List Deriv) (guards : List Deriv)
  -- a boolean test and both branches defined: whichever is taken has a value
  | iteDefined (c t e : Term) (dc dt de : Deriv)
  -- defined (a % b), 0 < b ⊢ a % b < b
  | remBelow (t : Term) (d dPos : Deriv)
  -- defined a, unsigned, and a literal c that is not 0: the k-th fact of `divFacts` about `a / c` and `a % c`
  | divParts (a : Term) (ty : Ty) (c : Nat) (d : Deriv) (k : Nat)
  -- what d shows of a signed a, its value or its sign, and a positive literal c: the k-th fact of
  -- `sdivFacts` about `a / c` and `a % c`
  | sdivParts (a : Term) (ty : Ty) (c : Nat) (d : Deriv) (k : Nat)
  -- defined a, where t is an unsigned shift or mask of a by a literal: the equation `shiftFact` names
  | shiftAs (t : Term) (d : Deriv)
  -- defined a, signed, and a literal count k below the sign bit: the j-th fact of `sshrFacts`
  | sshrParts (a : Term) (ty : Ty) (k : Nat) (d : Deriv) (j : Nat)
  -- defined (0 / b) or (0 % b): it is 0
  | zeroDiv (t : Term) (d : Deriv)
  -- defined t, a boolean: same (!!t) t
  | notNot (t : Term) (d : Deriv)
  -- hypotheses that are truths imply a defined goal, by bit-blasting and an LRAT certificate
  | bvDecide (hyps : List Nat) (goal : Term) (dDef : Deriv) (cert : String)
  -- the same over templates, each defined closed atom read as the fresh variable in `zs` beside it:
  -- what `prems` show true and the goal are the templates with the atoms put back
  | bvAtoms (prems : List Deriv) (zs : List Nat) (atoms : List Term) (dAtoms : List Deriv)
      (templates : List Term) (goal : Term) (dDef : Deriv) (cert : String)
  -- the same atoms and templates, the goal shown by integer linear arithmetic over the integer
  -- variables, each comparison taken in only once its sides are shown inside the sort
  | linAtoms (prems : List Deriv) (zs : List Nat) (atoms : List Term) (dAtoms : List Deriv)
      (templates : List Term) (goal : Term) (dDef : Deriv) (cert : LinCert)
  -- two defined terms with one polynomial normal form at width w
  | ring (w : Nat) (t u : Term) (dt du : Deriv)
  -- field i of a defined value whose datatype has one constructor, which it is made with
  | fieldDefined (d : Deriv) (i : Nat)
  -- a defined value of a datatype and one defined arm per constructor, none reading a field
  | matchDefined (ty : Ty) (s : Term) (arms : List Term) (d : Deriv) (defs : List Deriv)
  -- either side of a true `a && b`, which is `if a then b else false`
  | andElim (d : Deriv) (right : Bool)
  -- what the i-th derivation of the enclosing `lets` showed, in the same context
  | ref (i : Nat)
  -- each of `ds` checked once, in order, each able to `ref` those before it, then `body` with all
  | lets (ds : List Deriv) (body : Deriv)
  deriving Repr, Inhabited

inductive Proof where
  | close (d : Deriv)
  | cut (a : Atom) (d : Deriv) (p : Proof)
  -- one case per constructor of x's datatype, its fields named `fresh`. a field of x's own sort
  -- gets the sequent itself as a lemma, over the `generalize` variables
  | split (x : Nat) (generalize : List Nat) (fresh : List (List Nat)) (cases : List Proof)
  | boolCases (t : Term) (d : Deriv) (whenTrue whenFalse : Proof)
  -- induction on the value of an unsigned measure `m`, held in the fresh variable `k`: the body has
  -- `k == m`, and the sequent itself over the `generalize` variables wherever `m < k`
  | induct (m : Term) (k : Nat) (generalize : List Nat) (d : Deriv) (body : Proof)
  -- a defined term held in the fresh variable `z`: the body has `same t z`, so a split on `z` is a case
  -- analysis of the term's value
  | name (t : Term) (z : Nat) (d : Deriv) (body : Proof)
  -- fact `k` of the sequence theory, over functions that have the theory's bodies
  | theory (k : Nat) (shape : SeqShape)
  -- a lemma of this proof's own: `L` shown by `proof` where the sequent's hypotheses hold, its own
  -- variables fresh and every other read from here, then the sequent shown by `body` with `L` among the
  -- lemmas. what lets two inductions share a hypothesis: a lemma proven inside an induction's body reads
  -- the induction's lemma, and the body reads it
  | lemma (L : Sequent) (proof : Proof) (body : Proof)
  deriving Repr, Inhabited

structure DCtx where
  P : Program
  vars : List (Nat × Ty)
  hyps : List Atom
  lemmas : List Sequent
  -- what the derivations of the enclosing `lets` showed, which a `ref` reads
  known : Array Atom

def Term.strictArg : Term → Nat → Option Term
  | .ctor _ _ args, i => args[i]?
  | .app _ _ args, i => args[i]?
  | .match _ s _, i => if i = 0 then some s else none
  | .ite c _ _, i => if i = 0 then some c else none
  | .un _ _ _ a, i => if i = 0 then some a else none
  | .bin _ _ _ a b, i => if i = 0 then some a else if i = 1 then some b else none
  | _, _ => none

def Term.operands : Term → List Term
  | .bin _ _ _ a b => [a, b]
  | .un _ _ _ a => [a]
  | _ => []

def notEq (aty : Ty) (b : Term) (n : Nat) : Term := .un .not .bool .bool (.bin .eq .bool aty b (.int aty n))

-- the lowest signed value over -1 has no quotient in the sort
def lowestOverMinusOne (aty : Ty) (a b : Term) : Term :=
  .ite (.bin .eq .bool aty a (.int aty (2 ^ (aty.width - 1)))) (notEq aty b (2 ^ aty.width - 1)) (.bool true)

-- what an operator needs of its operands beyond having values
def Term.opGuards : Term → Option (List Term)
  | .bin op _ aty a b =>
    match op with
    | .add | .sub | .mul | .bitAnd | .bitOr | .bitXor | .eq | .lt | .le => some []
    | .div | .rem =>
      if aty.signed then some [notEq aty b 0, lowestOverMinusOne aty a b] else some [notEq aty b 0]
    | .shl | .shr =>
      if aty.signed then some [.bin .le .bool aty (.int aty 0) b, .bin .lt .bool aty b (.int aty aty.width)]
      else some [.bin .lt .bool aty b (.int aty aty.width)]
    | _ => none
  | .un op _ _ _ =>
    match op with
    | .neg | .bitNot | .cast | .not => some []
    | _ => none
  | _ => none

def Term.isLeaf : Term → Bool
  | .var .. | .int .. | .bool _ => true
  | _ => false

def Atom.truthOf? : Atom → Option Term
  | .same p (.bool true) => some p
  | _ => none

def closedTerm (t : Term) : Bool := t.varsIn (fun _ => false) && t.scoped 0


def namesOf (vars : List (Nat × Ty)) : List Nat := vars.map (·.1)

mutual
  def checkDeriv (C : DCtx) : Deriv → Option Atom
    | .hyp i => C.hyps[i]?
    | .lemma k args defs prems =>
      match C.lemmas[k]? with
      | some L =>
        let σ := substOfList (namesOf L.vars) args
        if (namesOf L.vars).Nodup ∧ Term.scopedList 0 args ∧
            typeOfList C.P (paramCtx C.vars) [] args = some (L.vars.map (·.2)) then
          match checkDerivs C defs, checkDerivs C prems with
          | some ds, some ps =>
            if Atom.beqList ds (args.map .defined) && Atom.beqList ps (L.hyps.map (·.subst σ)) then
              some (L.goal.subst σ)
            else none
          | _, _ => none
        else none
      | none => none
    | .refl t => some (.same t t)
    | .symm d =>
      match checkDeriv C d with
      | some (.same t u) => some (.same u t)
      | _ => none
    | .trans d₁ d₂ =>
      match checkDeriv C d₁, checkDeriv C d₂ with
      | some (.same t u), some (.same u' w) => if u.beq u' then some (.same t w) else none
      | _, _ => none
    | .definedOfSame dSame dDef =>
      match checkDeriv C dSame, checkDeriv C dDef with
      | some (.same t u), some (.defined u') => if u.beq u' then some (.defined t) else none
      | _, _ => none
    | .rewrite z template dSame d =>
      match checkDeriv C dSame, checkDeriv C d with
      | some (.same a b), some got =>
        if a.scoped 0 && b.scoped 0 && got.beq (template.subst (single z b)) then
          some (template.subst (single z a))
        else none
      | _, _ => none
    | .compute t u fuel =>
      if closedTerm t && closedTerm u then
        match evalClosed C.P fuel t, evalClosed C.P fuel u with
        | some v, some w => if v = w then some (.same t u) else none
        | _, _ => none
      else none
    | .computeDefined t fuel =>
      if closedTerm t then
        match evalClosed C.P fuel t with
        | some _ => some (.defined t)
        | none => none
      else none
    | .leaf t => if t.isLeaf then some (.defined t) else none
    | .ctorDefined d c args defs =>
      match checkDerivs C defs with
      | some ds => if Atom.beqList ds (args.map .defined) then some (.defined (.ctor d c args)) else none
      | none => none
    | .opaqueDefined fn ty args defs =>
      match C.P.functions[fn]? with
      | some F =>
        if F.body.isNone then
          match checkDerivs C defs with
          | some ds => if Atom.beqList ds (args.map .defined) then some (.defined (.app fn ty args)) else none
          | none => none
        else none
      | none => none
    | .strict d i =>
      match checkDeriv C d with
      | some (.defined t) =>
        match t.strictArg i with
        | some s => some (.defined s)
        | none => none
      | _ => none
    | .unfold fn ty args defs =>
      match C.P.functions[fn]? with
      | some F =>
        match F.body with
        | some body =>
          if args.length = F.params.length ∧ Term.scopedList 0 args ∧
              body.varsIn (fun i => (namesOf F.params).contains i) then
            match checkDerivs C defs with
            | some ds =>
              if Atom.beqList ds (args.map .defined) then
                some (.same (.app fn ty args) (body.subst (substOfList (namesOf F.params) args)))
              else none
            | none => none
          else none
        | none => none
      | none => none
    | .matchCtor ty d c args arms defs =>
      match arms[c]? with
      | some arm =>
        if Term.scopedList 0 args then
          match checkDerivs C defs with
          | some ds =>
            if Atom.beqList ds (args.map .defined) then
              some (.same (.match ty (.ctor d c args) arms) (arm.instField 0 args))
            else none
          | none => none
        else none
      | none => none
    | .iteTrue c t e d =>
      match checkDeriv C d with
      | some got => if got.beq (Atom.truth c) then some (.same (.ite c t e) t) else none
      | none => none
    | .iteFalse c t e d =>
      match checkDeriv C d with
      | some got =>
        if got.beq (.same c (.bool false)) || got.beq (Atom.truth (.un .not .bool .bool c)) then
          some (.same (.ite c t e) e)
        else none
      | none => none
    | .eqTrue d =>
      match checkDeriv C d with
      | some (.same (.bin .eq _ _ a b) (.bool true)) => some (.same a b)
      | _ => none
    | .eqRefl ty argTy d =>
      match checkDeriv C d with
      | some (.defined t) => some (Atom.truth (.bin .eq ty argTy t t))
      | _ => none
    | .opDefined t defs guards =>
      match t.opGuards, typeOf C.P (paramCtx C.vars) [] t with
      | some gs, some _ =>
        match checkDerivs C defs, checkDerivs C guards with
        | some ds, some hs =>
          if Atom.beqList ds (t.operands.map .defined) && Atom.beqList hs (gs.map Atom.truth) then
            some (.defined t)
          else none
        | _, _ => none
      | _, _ => none
    | .iteDefined c t e dc dt de =>
      if typeOf C.P (paramCtx C.vars) [] c == some .bool then
        match checkDeriv C dc, checkDeriv C dt, checkDeriv C de with
        | some a, some b, some d =>
          if a.beq (.defined c) && b.beq (.defined t) && d.beq (.defined e) then some (.defined (.ite c t e))
          else none
        | _, _, _ => none
      else none
    | .remBelow t d dPos =>
      match t with
      | .bin .rem ty aty _ b =>
        match checkDeriv C d, checkDeriv C dPos with
        | some a1, some a2 =>
          if ty == aty && a1.beq (.defined t) && a2.beq (Atom.truth (.bin .lt .bool aty (.int aty 0) b)) then
            some (Atom.truth (.bin .lt .bool aty t b))
          else none
        | _, _ => none
      | _ => none
    | .divParts a ty c d k =>
      match ty, checkDeriv C d, (divFacts a ty c)[k]? with
      | .int w false, some got, some fact =>
        if typeOf C.P (paramCtx C.vars) [] a == some ty && c % 2 ^ w != 0 && got.beq (.defined a) then
          some (Atom.truth fact)
        else none
      | _, _, _ => none
    | .sdivParts a ty c d k =>
      match ty, checkDeriv C d with
      | .int w true, some got =>
        match DivKnown.of a ty got with
        | some known =>
          match (sdivFacts a ty c known)[k]? with
          | some fact =>
            if typeOf C.P (paramCtx C.vars) [] a == some ty && positiveLit w c then some (Atom.truth fact)
            else none
          | none => none
        | none => none
      | _, _ => none
    | .shiftAs t d =>
      match shiftFact t, checkDeriv C d with
      | some (a, ty, fact), some got =>
        if typeOf C.P (paramCtx C.vars) [] a == some ty && got.beq (.defined a) then some (Atom.truth fact)
        else none
      | _, _ => none
    | .sshrParts a ty k d j =>
      match ty, checkDeriv C d, (sshrFacts a ty k)[j]? with
      | .int w true, some got, some fact =>
        if typeOf C.P (paramCtx C.vars) [] a == some ty && k + 1 < w && got.beq (.defined a) then
          some (Atom.truth fact)
        else none
      | _, _, _ => none
    | .zeroDiv t d =>
      match t, checkDeriv C d with
      | .bin op ty _ (.int lty z) _, some got =>
        if (op == .div || op == .rem) && lty == ty && z % 2 ^ ty.width == 0 && got.beq (.defined t) then
          some (Atom.truth (.bin .eq .bool ty t (.int ty 0)))
        else none
      | _, _ => none
    | .notNot t d =>
      match checkDeriv C d with
      | some got =>
        if typeOf C.P (paramCtx C.vars) [] t == some .bool && got.beq (.defined t) then
          some (.same (.un .not .bool .bool (.un .not .bool .bool t)) t)
        else none
      | none => none
    | .bvDecide hs goal dDef cert =>
      match hs.mapM (fun i => C.hyps[i]? >>= Atom.truthOf?) with
      | some ps =>
        match ps.mapM (bvForm C.P (paramCtx C.vars)), bvForm C.P (paramCtx C.vars) goal, checkDeriv C dDef with
        | some Ps, some G, some got =>
          if got.beq (.defined goal) &&
              Std.Tactic.BVDecide.Reflect.verifyBVExpr (bvQuery C.P C.vars Ps G) cert then
            some (Atom.truth goal)
          else none
        | _, _, _ => none
      | none => none
    | .bvAtoms prems zs atoms dAtoms templates goal dDef cert =>
      let σ := substOfList zs atoms
      match checkDerivs C prems, atoms.mapM (typeOf C.P (paramCtx C.vars) []),
          checkDerivs C dAtoms, checkDeriv C dDef with
      | some qs, some τs, some ds, some got =>
        let vars' := C.vars ++ zs.zip τs
        if zs.Nodup && zs.all (fun z => !(namesOf C.vars).contains z) && zs.length == atoms.length &&
            atoms.all (·.scoped 0) && Atom.beqList ds (atoms.map .defined) &&
            Atom.beqList qs (templates.map fun p => Atom.truth (p.subst σ)) && got.beq (.defined (goal.subst σ)) then
          match templates.mapM (bvForm C.P (paramCtx vars')), bvForm C.P (paramCtx vars') goal with
          | some Ps, some G =>
            if Std.Tactic.BVDecide.Reflect.verifyBVExpr (bvQuery C.P vars' Ps G) cert then
              some (Atom.truth (goal.subst σ))
            else none
          | _, _ => none
        else none
      | _, _, _, _ => none
    | .linAtoms prems zs atoms dAtoms templates goal dDef cert =>
      let σ := substOfList zs atoms
      match checkDerivs C prems, atoms.mapM (typeOf C.P (paramCtx C.vars) []),
          checkDerivs C dAtoms, checkDeriv C dDef with
      | some qs, some τs, some ds, some got =>
        let vars' := C.vars ++ zs.zip τs
        if zs.Nodup && zs.all (fun z => !(namesOf C.vars).contains z) && zs.length == atoms.length &&
            atoms.all (·.scoped 0) && Atom.beqList ds (atoms.map .defined) &&
            Atom.beqList qs (templates.map fun p => Atom.truth (p.subst σ)) && got.beq (.defined (goal.subst σ)) &&
            linCheck (paramCtx vars') (linVars vars') templates goal cert then
          some (Atom.truth (goal.subst σ))
        else none
      | _, _, _, _ => none
    | .ring w t u dt du =>
      match ringExpr (paramCtx C.vars) w t, ringExpr (paramCtx C.vars) w u, checkDeriv C dt, checkDeriv C du with
      | some e₁, some e₂, some a₁, some a₂ =>
        if e₁.toPoly == e₂.toPoly && a₁.beq (.defined t) && a₂.beq (.defined u) then some (.same t u)
        else none
      | _, _, _, _ => none
    | .andElim d right =>
      match checkDeriv C d with
      | some (.same (.ite a b (.bool false)) (.bool true)) => some (Atom.truth (if right then b else a))
      | _ => none
    | .fieldDefined d i =>
      match checkDeriv C d with
      | some (.defined s) =>
        match typeOf C.P (paramCtx C.vars) [] s with
        | some (.data D) =>
          if (C.P.datatypes[D]?).map (·.ctors.length) = some 1 then
            match C.P.ctorFields? D 0 with
            | some fields =>
              match fields[i]? with
              | some ty => some (.defined (.match ty s [.field 0 i ty]))
              | none => none
            | none => none
          else none
        | _ => none
      | _ => none
    | .matchDefined ty s arms d defs =>
      match checkDeriv C d, checkDerivs C defs, typeOf C.P (paramCtx C.vars) [] s with
      | some a, some ds, some (.data D) =>
        if a.beq (.defined s) && Atom.beqList ds (arms.map .defined) && Term.scopedList 0 arms &&
            (C.P.datatypes[D]?).map (·.ctors.length) == some arms.length then
          some (.defined (.match ty s arms))
        else none
      | _, _, _ => none
    | .ref i => C.known[i]?
    | .lets ds body =>
      match checkLets C ds with
      | some ks => checkDeriv { C with known := ks } body
      | none => none

  -- each derivation checked once, what it shows joining what the ones after it may read
  def checkLets (C : DCtx) : List Deriv → Option (Array Atom)
    | [] => some C.known
    | d :: ds =>
      match checkDeriv C d with
      | some a => checkLets { C with known := C.known.push a } ds
      | none => none

  def checkDerivs (C : DCtx) : List Deriv → Option (List Atom)
    | [] => some []
    | d :: ds =>
      match checkDeriv C d, checkDerivs C ds with
      | some a, some as => some (a :: as)
      | _, _ => none
end

def Sequent.subst (σ : Nat → Option Term) (s : Sequent) (vars : List (Nat × Ty)) : Sequent :=
  { vars := vars, hyps := s.hyps.map (·.subst σ), goal := s.goal.subst σ }

-- a lemma survives a split when none of the variables the split changes is free in it
def Sequent.untouched (L : Sequent) (bad : Nat → Bool) : Bool :=
  L.atoms.all (·.varsIn (fun i => (namesOf L.vars).contains i || !bad i))

def fieldVars (names : List Nat) (tys : List Ty) : List Term :=
  (names.zip tys).map fun (n, ty) => .var n ty

-- what one case of a split on x owes, and the lemmas it gets
def splitCase (s : Sequent) (x d c : Nat) (gen : List Nat) (names : List Nat) (tys : List Ty) :
    Sequent × List Sequent :=
  let caseSeq := s.subst (single x (.ctor d c (fieldVars names tys)))
    ((s.vars.filter (·.1 != x)) ++ names.zip tys)
  let genVars := s.vars.filter (fun v => gen.contains v.1)
  let ihs := (names.zip tys).filterMap fun (n, ty) =>
    if ty = .data d then some (s.subst (single x (.var n ty)) genVars) else none
  (caseSeq, ihs)

-- what the body of an induction on `m` owes: the sequent, with `k` holding the measure's value
def inductBody (s : Sequent) (m : Term) (k : Nat) (τ : Ty) : Sequent :=
  { vars := s.vars ++ [(k, τ)], hyps := s.hyps ++ [Atom.truth (.bin .eq .bool τ (.var k τ) m)], goal := s.goal }

-- what the body of a naming owes: the sequent, with `z` holding the term's value
def nameBody (s : Sequent) (t : Term) (z : Nat) (τ : Ty) : Sequent :=
  { vars := s.vars ++ [(z, τ)], hyps := s.hyps ++ [.same t (.var z τ)], goal := s.goal }

-- and the lemma it gets: the sequent wherever the measure is below `k`
def inductHyp (s : Sequent) (m : Term) (k : Nat) (τ : Ty) (gen : List Nat) : Sequent :=
  { vars := s.vars.filter (fun v => gen.contains v.1)
    hyps := s.hyps ++ [Atom.truth (.bin .lt .bool τ m (.var k τ))]
    goal := s.goal }

-- a function with these parameter sorts and this result, whose body is the one `body` builds over
-- its own parameters
def fnShaped (P : Program) (fn : Nat) (sorts : List Ty) (result : Ty) (body : List Nat → Term) : Bool :=
  match P.functions[fn]? with
  | some F =>
    F.params.map (·.2) == sorts && F.result == result && decide (F.params.map (·.1)).Nodup &&
      match F.body with
      | some b => b.beq (body (F.params.map (·.1)))
      | none => false
  | none => false

def optShaped (fn : Option Nat) (ok : Nat → Bool) : Bool :=
  match fn with
  | some f => ok f
  | none => true

-- the datatype is `empty | push(init, last)` and every function the shape names has the theory's body
def seqShapeOk (P : Program) (sh : SeqShape) : Bool :=
  open SeqBody in
  let D := Ty.data sh.d
  let L := lenTy sh.w
  let E := sh.elem
  let d := sh.d
  let w := sh.w
  -- every body but `cat`'s reads a length
  let withCount := fun (ok : Nat → Bool) => match sh.count with
    | some c => ok c
    | none => false
  (match P.datatypes[d]? with
   | some T => T.ctors.map (·.fields) == [[], [D, E]]
   | none => false) &&
  optShaped sh.count (fun c => fnShaped P c [D] L fun
    | [s] => countBody d w c s
    | _ => .bool false) &&
  optShaped sh.fits (fun f => withCount fun c => fnShaped P f [D] .bool fun
    | [s] => fitsBody d w c f s
    | _ => .bool false) &&
  optShaped sh.get (fun g => withCount fun c => fnShaped P g [D, L] E fun
    | [s, i] => getBody d w c g E s i
    | _ => .bool false) &&
  optShaped sh.set (fun f => withCount fun c => fnShaped P f [D, L, E] D fun
    | [s, i, x] => setBody d w c f E s i x
    | _ => .bool false) &&
  optShaped sh.take (fun f => withCount fun c => fnShaped P f [D, L] D fun
    | [s, n] => takeBody d w c f s n
    | _ => .bool false) &&
  optShaped sh.drop (fun f => withCount fun c => fnShaped P f [D, L] D fun
    | [s, k] => dropBody d w c f E s k
    | _ => .bool false) &&
  optShaped sh.cat (fun f => fnShaped P f [D, D] D fun
    | [a, b] => catBody d f E a b
    | _ => .bool false) &&
  -- an order needs elements that are unsigned integers, and reads them with `get`
  optShaped sh.less (fun f => withCount fun c =>
    match sh.get, E with
    | some g, .int ew false => fnShaped P f [D, D, L] .bool fun
      | [a, b, i] => lessBody d w c g f ew a b i
      | _ => .bool false
    | _, _ => false) &&
  optShaped sh.mismatch (fun f => withCount fun c =>
    match sh.get with
    | some g => fnShaped P f [D, D, L] L fun
      | [a, b, i] => mismatchBody d w c g f E a b i
      | _ => .bool false
    | none => false) &&
  optShaped sh.grow (fun g => withCount fun c => fnShaped P g [D, E] D fun
    | [s, x] => growBody d w c E s x
    | _ => .bool false)

mutual
  def checkProof (P : Program) (laws : List Sequent) : List Sequent → Sequent → Proof → Bool
    | locals, s, .close d =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
      | some a => a.beq s.goal
      | none => false
    | locals, s, .cut a d p =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
      | some got => got.beq a && checkProof P laws locals { s with hyps := s.hyps ++ [a] } p
      | none => false
    | locals, s, .split x gen fresh cases =>
      match s.vars.lookup x with
      | some (.data d) =>
        match P.datatypes[d]? with
        | some D =>
          let names := namesOf s.vars
          let bad := fun i => i == x || gen.contains i || fresh.flatten.contains i
          names.Nodup && gen.all (fun g => names.contains g && g != x) &&
            fresh.flatten.Nodup && fresh.flatten.all (fun f => !names.contains f) &&
            s.atoms.all (·.varsIn names.contains) &&
            checkCases P laws (locals.filter (·.untouched bad)) s x d gen 0 D.ctors fresh cases
        | none => false
      | _ => false
    | locals, s, .boolCases t d pt pf =>
      t.scoped 0 && typeOf P (paramCtx s.vars) [] t == some .bool &&
        (match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
         | some got => got.beq (.defined t)
         | none => false) &&
        checkProof P laws locals { s with hyps := s.hyps ++ [Atom.truth t] } pt &&
        checkProof P laws locals { s with hyps := s.hyps ++ [.same t (.bool false)] } pf
    | locals, s, .induct m k gen d body =>
      match typeOf P (paramCtx s.vars) [] m with
      | some (.int w false) =>
        let names := namesOf s.vars
        let kept := locals.filter (·.untouched (fun i => i == k || gen.contains i))
        !names.contains k && m.varsIn names.contains && s.atoms.all (·.varsIn names.contains) &&
          (match checkDeriv ⟨P, s.vars, s.hyps, laws ++ kept, #[]⟩ d with
           | some got => got.beq (.defined m)
           | none => false) &&
          checkProof P laws (kept ++ [inductHyp s m k (.int w false) gen]) (inductBody s m k (.int w false)) body
      | _ => false
    | locals, s, .name t z d body =>
      match typeOf P (paramCtx s.vars) [] t with
      | some τ =>
        let names := namesOf s.vars
        !names.contains z && t.scoped 0 && t.varsIn names.contains && s.atoms.all (·.varsIn names.contains) &&
          (match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩ d with
           | some got => got.beq (.defined t)
           | none => false) &&
          checkProof P laws (locals.filter (·.untouched (· == z))) (nameBody s t z τ) body
      | none => false
    | locals, s, .lemma L pL body =>
      let names := namesOf s.vars
      let own := namesOf L.vars
      own.all (fun i => !names.contains i) && s.atoms.all (·.varsIn names.contains) &&
        checkProof P laws (locals.filter (·.untouched own.contains))
          { vars := s.vars ++ L.vars, hyps := s.hyps ++ L.hyps, goal := L.goal } pL &&
        checkProof P laws (locals ++ [L]) s body
    | _, s, .theory k sh =>
      seqShapeOk P sh &&
        match sh.fact k with
        | some L => L.params == s.vars && Atom.beqList L.sequent.hyps s.hyps && L.sequent.goal.beq s.goal
        | none => false

  def checkCases (P : Program) (laws : List Sequent) (locals : List Sequent) (s : Sequent) (x d : Nat)
      (gen : List Nat) : Nat → List Constructor → List (List Nat) → List Proof → Bool
    | _, [], [], [] => true
    | c, C :: cs, names :: fresh, p :: ps =>
      names.length == C.fields.length &&
        (let (caseSeq, ihs) := splitCase s x d c gen names C.fields
         checkProof P laws (locals ++ ihs) caseSeq p) &&
        checkCases P laws locals s x d gen (c + 1) cs fresh ps
    | _, _, _, _ => false
end

-- a function names each parameter once
def Program.paramsApart (P : Program) : Bool := P.functions.all fun F => (namesOf F.params).Nodup

-- what a program must be for any of its laws to be checked. where a sort had no value every law over it
-- would hold of nothing, and where a function with no body answers one there would be no reading at all
def Program.checkable (P : Program) : Bool := P.wellTyped && P.paramsApart && P.inhabited

def Law.wellFormed (P : Program) (law : Law) : Bool :=
  (namesOf law.params).Nodup && law.params.all (·.2.known P) &&
    law.sequent.atoms.all (fun a => a.scoped && a.varsIn (namesOf law.params).contains) &&
    (law.claim :: law.premises).all (fun t => typeOf P (paramCtx law.params) [] t == some .bool)

theorem Program.checkable_typed {P : Program} (h : P.checkable = true) : P.wellTyped = true := by
  simp only [Program.checkable, Bool.and_eq_true] at h; exact h.1.1

-- **the hypothesis of every soundness theorem below is one that something meets**
theorem Program.checkable_interp {P : Program} (h : P.checkable = true) : ∃ I : Interp, I.WellTyped P := by
  simp only [Program.checkable, Bool.and_eq_true] at h; exact Program.inhabited_interp h.2

theorem known_env {P : Program} (h : P.checkable = true) : ∀ (params : List (Nat × Ty)),
    (namesOf params).Nodup → (∀ v ∈ params, v.2.known P = true) → ∃ ρ : Env, Env.wellSorted P ρ params
  | [], _, _ => ⟨fun _ => default, fun _ hv => by cases hv⟩
  | (x, τ) :: params, hnd, hk => by
    simp only [namesOf, List.map_cons, List.nodup_cons] at hnd
    obtain ⟨ρ, hρ⟩ := known_env h params hnd.2 (fun v hv => hk v (List.mem_cons_of_mem _ hv))
    simp only [Program.checkable, Bool.and_eq_true] at h
    obtain ⟨w, hw⟩ := Program.known_value h.2 (hk (x, τ) (by simp))
    refine ⟨fun i => if i = x then w else ρ i, fun v hv => ?_⟩
    rcases List.mem_cons.mp hv with rfl | hv
    · simpa using hw
    · have : v.1 ≠ x := fun e => hnd.1 (e ▸ List.mem_map_of_mem hv)
      simpa [this] using hρ v hv

-- a law's parameters have values: none speaks of nothing for the sorts it ranges over
theorem Law.wellFormed_env {P : Program} {law : Law} (hP : P.checkable = true) (h : law.wellFormed P = true) :
    ∃ ρ : Env, Env.wellSorted P ρ law.params := by
  simp only [Law.wellFormed, Bool.and_eq_true, decide_eq_true_eq] at h
  exact known_env hP law.params h.1.1.1 (List.all_eq_true.mp h.1.1.2)

/-
a module's laws, in dependency order: each may use the axioms and the laws before it. the axioms are
assumed, so a law proven here holds wherever they do
-/
def checkLaws (P : Program) (axioms : List Law) : List Law → List Proof → Bool
  | laws, proofs =>
    P.checkable && axioms.all (Law.wellFormed P) && go (axioms.map Law.sequent) laws proofs
where
  go (known : List Sequent) : List Law → List Proof → Bool
    | [], [] => true
    | law :: laws, proof :: proofs =>
      law.wellFormed P && checkProof P known [] law.sequent proof &&
        go (known ++ [law.sequent]) laws proofs
    | _, _ => false

end EchoKernel
