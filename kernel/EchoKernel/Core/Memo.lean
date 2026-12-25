import EchoKernel.Core.Interpreter
import Std.Data.HashMap

/-
the evaluator the checker runs on a closed term. it is `evalTerm` with one difference: a call it has
evaluated once in a body is not evaluated again there. a translated body names a local's value at
every read of it, so a loop's answer read field by field would otherwise be computed once per field,
and a chain of writes to one value doubles that at every write.

what it answers carries its own proof that it agrees with `Eval`, so a remembered value is one that
was shown, and a lookup only has to show that the term it was asked for is the one remembered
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

mutual
  theorem Term.eq_of_beq : ∀ {a b : Term}, a.beq b = true → a = b
    | .var i ty, .var j ty', h => by simp [Term.beq] at h; rw [h.1, h.2]
    | .field d i ty, .field d' i' ty', h => by simp [Term.beq] at h; rw [h.1.1, h.1.2, h.2]
    | .int ty b, .int ty' b', h => by simp [Term.beq] at h; rw [h.1, h.2]
    | .bool b, .bool b', h => by simp [Term.beq] at h; rw [h]
    | .ctor d c as, .ctor d' c' as', h => by
      simp only [Term.beq, Bool.and_eq_true, beq_iff_eq] at h
      rw [h.1.1, h.1.2, Term.eq_of_beqList h.2]
    | .app f ty as, .app f' ty' as', h => by
      simp only [Term.beq, Bool.and_eq_true, beq_iff_eq] at h
      rw [h.1.1, h.1.2, Term.eq_of_beqList h.2]
    | .match ty s as, .match ty' s' as', h => by
      simp only [Term.beq, Bool.and_eq_true, beq_iff_eq] at h
      rw [h.1.1, Term.eq_of_beq h.1.2, Term.eq_of_beqList h.2]
    | .ite c t e, .ite c' t' e', h => by
      simp only [Term.beq, Bool.and_eq_true] at h
      rw [Term.eq_of_beq h.1.1, Term.eq_of_beq h.1.2, Term.eq_of_beq h.2]
    | .un op ty aty a, .un op' ty' aty' a', h => by
      simp only [Term.beq, Bool.and_eq_true, beq_iff_eq] at h
      rw [h.1.1.1, h.1.1.2, h.1.2, Term.eq_of_beq h.2]
    | .bin op ty aty a b, .bin op' ty' aty' a' b', h => by
      simp only [Term.beq, Bool.and_eq_true, beq_iff_eq] at h
      rw [h.1.1.1.1, h.1.1.1.2, h.1.1.2, Term.eq_of_beq h.1.2, Term.eq_of_beq h.2]
    | .stop ty, .stop ty', h => by simp [Term.beq] at h; rw [h]
    | .var .., .field .., h | .var .., .int .., h | .var .., .bool _, h | .var .., .ctor .., h
    | .var .., .app .., h | .var .., .match .., h | .var .., .ite .., h | .var .., .un .., h
    | .var .., .bin .., h | .var .., .stop _, h => by simp [Term.beq] at h
    | .field .., .var .., h | .field .., .int .., h | .field .., .bool _, h | .field .., .ctor .., h
    | .field .., .app .., h | .field .., .match .., h | .field .., .ite .., h | .field .., .un .., h
    | .field .., .bin .., h | .field .., .stop _, h => by simp [Term.beq] at h
    | .int .., .var .., h | .int .., .field .., h | .int .., .bool _, h | .int .., .ctor .., h
    | .int .., .app .., h | .int .., .match .., h | .int .., .ite .., h | .int .., .un .., h
    | .int .., .bin .., h | .int .., .stop _, h => by simp [Term.beq] at h
    | .bool _, .var .., h | .bool _, .field .., h | .bool _, .int .., h | .bool _, .ctor .., h
    | .bool _, .app .., h | .bool _, .match .., h | .bool _, .ite .., h | .bool _, .un .., h
    | .bool _, .bin .., h | .bool _, .stop _, h => by simp [Term.beq] at h
    | .ctor .., .var .., h | .ctor .., .field .., h | .ctor .., .int .., h | .ctor .., .bool _, h
    | .ctor .., .app .., h | .ctor .., .match .., h | .ctor .., .ite .., h | .ctor .., .un .., h
    | .ctor .., .bin .., h | .ctor .., .stop _, h => by simp [Term.beq] at h
    | .app .., .var .., h | .app .., .field .., h | .app .., .int .., h | .app .., .bool _, h
    | .app .., .ctor .., h | .app .., .match .., h | .app .., .ite .., h | .app .., .un .., h
    | .app .., .bin .., h | .app .., .stop _, h => by simp [Term.beq] at h
    | .match .., .var .., h | .match .., .field .., h | .match .., .int .., h | .match .., .bool _, h
    | .match .., .ctor .., h | .match .., .app .., h | .match .., .ite .., h | .match .., .un .., h
    | .match .., .bin .., h | .match .., .stop _, h => by simp [Term.beq] at h
    | .ite .., .var .., h | .ite .., .field .., h | .ite .., .int .., h | .ite .., .bool _, h
    | .ite .., .ctor .., h | .ite .., .app .., h | .ite .., .match .., h | .ite .., .un .., h
    | .ite .., .bin .., h | .ite .., .stop _, h => by simp [Term.beq] at h
    | .un .., .var .., h | .un .., .field .., h | .un .., .int .., h | .un .., .bool _, h
    | .un .., .ctor .., h | .un .., .app .., h | .un .., .match .., h | .un .., .ite .., h
    | .un .., .bin .., h | .un .., .stop _, h => by simp [Term.beq] at h
    | .bin .., .var .., h | .bin .., .field .., h | .bin .., .int .., h | .bin .., .bool _, h
    | .bin .., .ctor .., h | .bin .., .app .., h | .bin .., .match .., h | .bin .., .ite .., h
    | .bin .., .un .., h | .bin .., .stop _, h => by simp [Term.beq] at h
    | .stop _, .var .., h | .stop _, .field .., h | .stop _, .int .., h | .stop _, .bool _, h
    | .stop _, .ctor .., h | .stop _, .app .., h | .stop _, .match .., h | .stop _, .ite .., h
    | .stop _, .un .., h | .stop _, .bin .., h => by simp [Term.beq] at h

  theorem Term.eq_of_beqList : ∀ {as bs : List Term}, Term.beqList as bs = true → as = bs
    | [], [], _ => rfl
    | a :: as, b :: bs, h => by
      simp only [Term.beqList, Bool.and_eq_true] at h
      rw [Term.eq_of_beq h.1, Term.eq_of_beqList h.2]
    | [], _ :: _, h => by simp [Term.beqList] at h
    | _ :: _, [], h => by simp [Term.beqList] at h
end

-- a value `t` has wherever the program is read: under every interpretation of its opaque calls
abbrev Shown (P : Program) (ρ : Env) (stk : Stack) (t : Term) := {v : Value // ∀ I, Eval P I ρ stk t v}
abbrev ShownList (P : Program) (ρ : Env) (stk : Stack) (ts : List Term) :=
  {vs : List Value // ∀ I, EvalList P I ρ stk ts vs}

structure Remembered (P : Program) (ρ : Env) (stk : Stack) where
  term : Term
  value : Shown P ρ stk term

-- the calls one body has evaluated, by digest
abbrev Memo (P : Program) (ρ : Env) (stk : Stack) := Std.HashMap UInt64 (List (Remembered P ρ stk))

def Memo.find (m : Memo P ρ stk) (t : Term) : Option (Shown P ρ stk t) :=
  go (m.getD t.digest [])
where
  go : List (Remembered P ρ stk) → Option (Shown P ρ stk t)
    | [] => none
    | r :: rs => if h : r.term.beq t = true then some (Term.eq_of_beq h ▸ r.value) else go rs

def Memo.remember (m : Memo P ρ stk) (t : Term) (v : Shown P ρ stk t) : Memo P ρ stk :=
  m.insert t.digest (⟨t, v⟩ :: m.getD t.digest [])

mutual
  def evalMemo (P : Program) : Nat → (ρ : Env) → (stk : Stack) → Memo P ρ stk → (t : Term) →
      Option (Shown P ρ stk t) × Memo P ρ stk
    | 0, _, _, m, _ => (none, m)
    | _ + 1, ρ, _, m, .var i _ => (some ⟨ρ i, fun _ => .var⟩, m)
    | _ + 1, _, stk, m, .field depth index _ =>
      match hs : stk[depth]? with
      | some fields =>
        match hf : fields[index]? with
        | some v => (some ⟨v, fun _ => .field hs hf⟩, m)
        | none => (none, m)
      | none => (none, m)
    | _ + 1, _, _, m, .int ty bits => (some ⟨.int (bits % 2 ^ ty.width), fun _ => .int⟩, m)
    | _ + 1, _, _, m, .bool b => (some ⟨.bool b, fun _ => .bool⟩, m)
    | fuel + 1, ρ, stk, m, .ctor _ c args =>
      match evalMemos P fuel ρ stk m args with
      | (some vs, m) => (some ⟨.data c vs.1, fun I => .ctor (vs.2 I)⟩, m)
      | (none, m) => (none, m)
    | fuel + 1, ρ, stk, m, .app fn ty args =>
      match m.find (.app fn ty args) with
      | some v => (some v, m)
      | none =>
        match hF : P.functions[fn]? with
        | some F =>
          match hb : F.body with
          | some body =>
            match evalMemos P fuel ρ stk m args with
            | (some vs, m) =>
              if hl : vs.1.length = F.params.length then
                match evalMemo P fuel (Env.bind (F.params.map (·.1)) vs.1) [] {} body with
                | (some v, _) =>
                  let shown : Shown P ρ stk (.app fn ty args) :=
                    ⟨v.1, fun I => .app hF hb (vs.2 I) hl (v.2 I)⟩
                  (some shown, m.remember _ shown)
                | (none, _) => (none, m)
              else (none, m)
            | (none, m) => (none, m)
          | none => (none, m)
        | none => (none, m)
    | fuel + 1, ρ, stk, m, .match _ s arms =>
      match evalMemo P fuel ρ stk m s with
      | (some ⟨.data c fields, hs⟩, m) =>
        match ha : arms[c]? with
        | some arm =>
          match evalMemo P fuel ρ (fields :: stk) {} arm with
          | (some v, _) => (some ⟨v.1, fun I => .matchArm (hs I) ha (v.2 I)⟩, m)
          | (none, _) => (none, m)
        | none => (none, m)
      | (_, m) => (none, m)
    | fuel + 1, ρ, stk, m, .ite test t e =>
      match evalMemo P fuel ρ stk m test with
      | (some ⟨.bool true, ht⟩, m) =>
        match evalMemo P fuel ρ stk m t with
        | (some v, m) => (some ⟨v.1, fun I => .iteTrue (ht I) (v.2 I)⟩, m)
        | (none, m) => (none, m)
      | (some ⟨.bool false, ht⟩, m) =>
        match evalMemo P fuel ρ stk m e with
        | (some v, m) => (some ⟨v.1, fun I => .iteFalse (ht I) (v.2 I)⟩, m)
        | (none, m) => (none, m)
      | (_, m) => (none, m)
    | fuel + 1, ρ, stk, m, .un op ty argTy a =>
      match evalMemo P fuel ρ stk m a with
      | (some va, m) =>
        match hv : applyUn op ty argTy va.1 with
        | some v => (some ⟨v, fun I => .un (va.2 I) hv⟩, m)
        | none => (none, m)
      | (none, m) => (none, m)
    | fuel + 1, ρ, stk, m, .bin op ty argTy a b =>
      match evalMemo P fuel ρ stk m a with
      | (some va, m) =>
        match evalMemo P fuel ρ stk m b with
        | (some vb, m) =>
          match hv : applyBin op ty argTy va.1 vb.1 with
          | some v => (some ⟨v, fun I => .bin (va.2 I) (vb.2 I) hv⟩, m)
          | none => (none, m)
        | (none, m) => (none, m)
      | (none, m) => (none, m)
    | _ + 1, _, _, m, .stop _ => (none, m)

  def evalMemos (P : Program) : Nat → (ρ : Env) → (stk : Stack) → Memo P ρ stk → (ts : List Term) →
      Option (ShownList P ρ stk ts) × Memo P ρ stk
    | 0, _, _, m, _ => (none, m)
    | _ + 1, _, _, m, [] => (some ⟨[], fun _ => .nil⟩, m)
    | fuel + 1, ρ, stk, m, t :: ts =>
      match evalMemo P fuel ρ stk m t with
      | (some v, m) =>
        match evalMemos P fuel ρ stk m ts with
        | (some vs, m) => (some ⟨v.1 :: vs.1, fun I => .cons (v.2 I) (vs.2 I)⟩, m)
        | (none, m) => (none, m)
      | (none, m) => (none, m)
end

def emptyEnv : Env := fun _ => default

-- what a closed term evaluates to, `fuel` deep
def evalClosed (P : Program) (fuel : Nat) (t : Term) : Option Value :=
  (evalMemo P fuel emptyEnv [] {} t).1.map (·.1)

theorem evalClosed_sound {P : Program} {fuel : Nat} {t : Term} {v : Value}
    (h : evalClosed P fuel t = some v) (I : Interp) : Eval P I emptyEnv [] t v := by
  unfold evalClosed at h
  cases hr : (evalMemo P fuel emptyEnv [] {} t).1 with
  | none => rw [hr] at h; cases h
  | some r => rw [hr] at h; cases h; exact r.2 I

end EchoKernel
