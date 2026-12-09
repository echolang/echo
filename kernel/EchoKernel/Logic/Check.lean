import EchoKernel.Logic.Sequent
import EchoKernel.Core.Interpreter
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

-- syntactic equality, only ever trusted in the direction `beq → =`
mutual
  def Term.beq : Term → Term → Bool
    | .var i ty, .var j ty' => i == j && ty == ty'
    | .field d i ty, .field d' i' ty' => d == d' && i == i' && ty == ty'
    | .int ty b, .int ty' b' => ty == ty' && b == b'
    | .bool b, .bool b' => b == b'
    | .ctor d c as, .ctor d' c' as' => d == d' && c == c' && Term.beqList as as'
    | .app f ty as, .app f' ty' as' => f == f' && ty == ty' && Term.beqList as as'
    | .match ty s as, .match ty' s' as' => ty == ty' && s.beq s' && Term.beqList as as'
    | .ite c t e, .ite c' t' e' => c.beq c' && t.beq t' && e.beq e'
    | .un op ty aty a, .un op' ty' aty' a' => op == op' && ty == ty' && aty == aty' && a.beq a'
    | .bin op ty aty a b, .bin op' ty' aty' a' b' =>
      op == op' && ty == ty' && aty == aty' && a.beq a' && b.beq b'
    | .stop ty, .stop ty' => ty == ty'
    | _, _ => false

  def Term.beqList : List Term → List Term → Bool
    | [], [] => true
    | a :: as, b :: bs => a.beq b && Term.beqList as bs
    | _, _ => false
end

def Atom.beq : Atom → Atom → Bool
  | .defined t, .defined t' => t.beq t'
  | .same t u, .same t' u' => t.beq t' && u.beq u'
  | _, _ => false

def Atom.beqList : List Atom → List Atom → Bool
  | [], [] => true
  | a :: as, b :: bs => a.beq b && Atom.beqList as bs
  | _, _ => false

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
  -- defined t ⊢ defined (the i-th operand t evaluates first)
  | strict (d : Deriv) (i : Nat)
  -- defined args ⊢ same (f(args)) (f's body over args)
  | unfold (fn : Nat) (ty : Ty) (args : List Term) (defs : List Deriv)
  -- defined args ⊢ same (match (ctor args) arms) (the arm, reading args)
  | matchCtor (ty : Ty) (d c : Nat) (args : List Term) (arms : List Term) (defs : List Deriv)
  | iteTrue (c t e : Term) (d : Deriv)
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
  -- hypotheses that are truths imply a defined goal, by bit-blasting and an LRAT certificate
  | bvDecide (hyps : List Nat) (goal : Term) (dDef : Deriv) (cert : String)
  -- the same over templates, each defined closed atom read as the fresh variable in `zs` beside it:
  -- what `prems` show true and the goal are the templates with the atoms put back
  | bvAtoms (prems : List Deriv) (zs : List Nat) (atoms : List Term) (dAtoms : List Deriv)
      (templates : List Term) (goal : Term) (dDef : Deriv) (cert : String)
  -- the same atoms and templates, the goal shown by integer linear arithmetic over the unsigned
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
  -- fact `k` of the sequence theory, over functions that have the theory's bodies
  | theory (k : Nat) (shape : SeqShape)
  deriving Repr, Inhabited

structure DCtx where
  P : Program
  vars : List (Nat × Ty)
  hyps : List Atom
  lemmas : List Sequent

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

def emptyEnv : Env := fun _ => default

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
        match evalTerm C.P fuel emptyEnv [] t, evalTerm C.P fuel emptyEnv [] u with
        | some v, some w => if v = w then some (.same t u) else none
        | _, _ => none
      else none
    | .computeDefined t fuel =>
      if closedTerm t then
        match evalTerm C.P fuel emptyEnv [] t with
        | some _ => some (.defined t)
        | none => none
      else none
    | .leaf t => if t.isLeaf then some (.defined t) else none
    | .ctorDefined d c args defs =>
      match checkDerivs C defs with
      | some ds => if Atom.beqList ds (args.map .defined) then some (.defined (.ctor d c args)) else none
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
      | some got => if got.beq (.same c (.bool false)) then some (.same (.ite c t e) e) else none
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
    | none => false)

mutual
  def checkProof (P : Program) (laws : List Sequent) : List Sequent → Sequent → Proof → Bool
    | locals, s, .close d =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals⟩ d with
      | some a => a.beq s.goal
      | none => false
    | locals, s, .cut a d p =>
      match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals⟩ d with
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
        (match checkDeriv ⟨P, s.vars, s.hyps, laws ++ locals⟩ d with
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
          (match checkDeriv ⟨P, s.vars, s.hyps, laws ++ kept⟩ d with
           | some got => got.beq (.defined m)
           | none => false) &&
          checkProof P laws (kept ++ [inductHyp s m k (.int w false) gen]) (inductBody s m k (.int w false)) body
      | _ => false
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

-- what a program must be for any of its laws to be checked
def Program.checkable (P : Program) : Bool := P.wellTyped

def Law.wellFormed (P : Program) (law : Law) : Bool :=
  (namesOf law.params).Nodup &&
    law.sequent.atoms.all (fun a => a.scoped && a.varsIn (namesOf law.params).contains) &&
    (law.claim :: law.premises).all (fun t => typeOf P (paramCtx law.params) [] t == some .bool)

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
