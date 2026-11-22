import EchoKernel.Core.Semantics

/-
the syntactic operations the rules need, and nothing that decides anything:
- `varsIn p`: every free variable satisfies p
- `scoped d`: every field reference reaches one of the d matches around the term
- `subst σ`: replace variables. a field reference is de Bruijn, so nothing is captured
- `instField k args`: what a match at depth k binds, read from the constructor's arguments
-/

namespace EchoKernel

mutual
  def Term.varsIn (p : Nat → Bool) : Term → Bool
    | .var i _ => p i
    | .field .. => true
    | .int .. => true
    | .bool _ => true
    | .ctor _ _ args => Term.varsInList p args
    | .app _ _ args => Term.varsInList p args
    | .match _ s arms => s.varsIn p && Term.varsInList p arms
    | .ite c t e => c.varsIn p && t.varsIn p && e.varsIn p
    | .un _ _ _ a => a.varsIn p
    | .bin _ _ _ a b => a.varsIn p && b.varsIn p
    | .stop _ => true

  def Term.varsInList (p : Nat → Bool) : List Term → Bool
    | [] => true
    | t :: ts => t.varsIn p && Term.varsInList p ts
end

mutual
  def Term.scoped : Nat → Term → Bool
    | _, .var .. => true
    | d, .field depth _ _ => depth < d
    | _, .int .. => true
    | _, .bool _ => true
    | d, .ctor _ _ args => Term.scopedList d args
    | d, .app _ _ args => Term.scopedList d args
    | d, .match _ s arms => s.scoped d && Term.scopedList (d + 1) arms
    | d, .ite c t e => c.scoped d && t.scoped d && e.scoped d
    | d, .un _ _ _ a => a.scoped d
    | d, .bin _ _ _ a b => a.scoped d && b.scoped d
    | _, .stop _ => true

  def Term.scopedList : Nat → List Term → Bool
    | _, [] => true
    | d, t :: ts => t.scoped d && Term.scopedList d ts
end

mutual
  def Term.subst (σ : Nat → Option Term) : Term → Term
    | .var i ty =>
      match σ i with
      | some s => s
      | none => .var i ty
    | .field d i ty => .field d i ty
    | .int ty b => .int ty b
    | .bool b => .bool b
    | .ctor d c args => .ctor d c (Term.substList σ args)
    | .app f ty args => .app f ty (Term.substList σ args)
    | .match ty s arms => .match ty (s.subst σ) (Term.substList σ arms)
    | .ite c t e => .ite (c.subst σ) (t.subst σ) (e.subst σ)
    | .un op ty aty a => .un op ty aty (a.subst σ)
    | .bin op ty aty a b => .bin op ty aty (a.subst σ) (b.subst σ)
    | .stop ty => .stop ty

  def Term.substList (σ : Nat → Option Term) : List Term → List Term
    | [] => []
    | t :: ts => t.subst σ :: Term.substList σ ts
end

-- the field references of the match at depth k read `args`; deeper ones close up by one. a
-- reference past the constructor's fields has no value either way
mutual
  def Term.instField (k : Nat) (args : List Term) : Term → Term
    | .var i ty => .var i ty
    | .field d i ty =>
      if d < k then .field d i ty
      else if d = k then (args[i]?).getD (.stop ty)
      else .field (d - 1) i ty
    | .int ty b => .int ty b
    | .bool b => .bool b
    | .ctor d c xs => .ctor d c (Term.instFieldList k args xs)
    | .app f ty xs => .app f ty (Term.instFieldList k args xs)
    | .match ty s arms => .match ty (s.instField k args) (Term.instFieldList (k + 1) args arms)
    | .ite c t e => .ite (c.instField k args) (t.instField k args) (e.instField k args)
    | .un op ty aty a => .un op ty aty (a.instField k args)
    | .bin op ty aty a b => .bin op ty aty (a.instField k args) (b.instField k args)
    | .stop ty => .stop ty

  def Term.instFieldList (k : Nat) (args : List Term) : List Term → List Term
    | [] => []
    | t :: ts => t.instField k args :: Term.instFieldList k args ts
end

def single (z : Nat) (s : Term) : Nat → Option Term := fun i => if i = z then some s else none

-- the variable map of a parameter list: the first binding of a name wins, as in `Env.bind`
def substOfList (names : List Nat) (terms : List Term) : Nat → Option Term :=
  fun i => (names.zip terms).lookup i

theorem Term.varsInList_iff {p : Nat → Bool} :
    ∀ {ts : List Term}, Term.varsInList p ts = true ↔ ∀ t ∈ ts, t.varsIn p = true
  | [] => by simp [Term.varsInList]
  | t :: ts => by simp [Term.varsInList, Term.varsInList_iff (ts := ts)]

theorem Term.scopedList_iff {d : Nat} :
    ∀ {ts : List Term}, Term.scopedList d ts = true ↔ ∀ t ∈ ts, t.scoped d = true
  | [] => by simp [Term.scopedList]
  | t :: ts => by simp [Term.scopedList, Term.scopedList_iff (ts := ts)]

theorem Term.substList_eq_map {σ : Nat → Option Term} :
    ∀ {ts : List Term}, Term.substList σ ts = ts.map (Term.subst σ)
  | [] => rfl
  | t :: ts => by simp [Term.substList, Term.substList_eq_map (ts := ts)]

theorem Term.instFieldList_eq_map {k : Nat} {args : List Term} :
    ∀ {ts : List Term}, Term.instFieldList k args ts = ts.map (Term.instField k args)
  | [] => rfl
  | t :: ts => by simp [Term.instFieldList, Term.instFieldList_eq_map (ts := ts)]

end EchoKernel
