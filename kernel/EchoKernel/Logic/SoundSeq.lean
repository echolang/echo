import EchoKernel.Logic.Lemmas

/-
the sequence theory is sound. a value of the datatype is a list of elements, the last one outermost
(`seqVal`), and each canonical body computes what its name says about that list: `count` its length
modulo 2^w, `get` an element, `take`, `drop` and `cat` the list operations. a fact is then a statement
about lists and naturals, read off the evaluations of its premises and its claim
-/

namespace EchoKernel.SeqSound

open EchoKernel

open SeqBody

variable {P : Program} {I : Interp}

/- values -/

def seqRev : List Value → Value
  | [] => .data 0 []
  | x :: r => .data 1 [seqRev r, x]

-- the value holding `xs`, the last element outermost
def seqVal (xs : List Value) : Value := seqRev xs.reverse

@[simp] theorem seqVal_nil : seqVal [] = .data 0 [] := rfl

@[simp] theorem seqVal_snoc (xs : List Value) (x : Value) : seqVal (xs ++ [x]) = .data 1 [seqVal xs, x] := by
  simp [seqVal, seqRev]

theorem seqVal_inj : ∀ {xs ys : List Value}, seqVal xs = seqVal ys → xs = ys := by
  intro xs ys h
  simp only [seqVal] at h
  have : ∀ {a b : List Value}, seqRev a = seqRev b → a = b := by
    intro a
    induction a with
    | nil => intro b hb; cases b with
      | nil => rfl
      | cons y r => simp [seqRev] at hb
    | cons x r ih => intro b hb; cases b with
      | nil => simp [seqRev] at hb
      | cons y r' => simp only [seqRev, Value.data.injEq, List.cons.injEq, and_true, true_and] at hb; rw [ih hb.1, hb.2]
  simpa using this h

theorem int_of_hasTy' {v : Value} {w : Nat} {s : Bool} (h : Value.hasTy P v (.int w s) = true) :
    ∃ n, v = .int n ∧ n < 2 ^ w := by
  cases v <;> simp [Value.hasTy] at h
  exact ⟨_, rfl, h⟩

-- a value of the datatype is a sequence
theorem seqVal_of_hasTy_le {d : Nat} {E : Ty} {T : Datatype} (hT : P.datatypes[d]? = some T)
    (hc : T.ctors.map (·.fields) = [[], [.data d, E]]) :
    ∀ (n : Nat) (v : Value), sizeOf v ≤ n → Value.hasTy P v (.data d) = true →
      ∃ xs, v = seqVal xs ∧ ∀ x ∈ xs, Value.hasTy P x E = true := by
  intro n
  induction n with
  | zero => intro v hs; cases v <;> simp at hs <;> omega
  | succ n ih =>
    intro v hs h
    cases v with
    | bool _ => simp [Value.hasTy] at h
    | int _ => simp [Value.hasTy] at h
    | data c fs =>
      have hf : P.ctorFields? d c = [[], [.data d, E]][c]? := by
        rw [← hc, List.getElem?_map]; simp [Program.ctorFields?, hT]
      simp only [Value.hasTy, hf] at h
      rcases c with _ | _ | c
      · cases fs with
        | nil => exact ⟨[], rfl, by simp⟩
        | cons _ _ => simp [Value.allHaveTy] at h
      · rcases fs with _ | ⟨r, _ | ⟨x, _ | ⟨_, _⟩⟩⟩
        · simp [Value.allHaveTy] at h
        · simp [Value.allHaveTy] at h
        · simp only [Nat.zero_add, List.getElem?_cons_succ, List.getElem?_cons_zero, Value.allHaveTy,
            Bool.and_eq_true] at h
          have : sizeOf r ≤ n := by simp at hs; omega
          obtain ⟨xs, rfl, hxs⟩ := ih r this h.1
          refine ⟨xs ++ [x], by simp, fun y hy => ?_⟩
          rcases List.mem_append.mp hy with hy | hy
          · exact hxs y hy
          · simp at hy; subst hy; exact h.2.1
        · simp [Value.allHaveTy] at h
      · simp at h

theorem seqVal_of_hasTy {d : Nat} {E : Ty} {T : Datatype} (hT : P.datatypes[d]? = some T)
    (hc : T.ctors.map (·.fields) = [[], [.data d, E]]) {v : Value} (h : Value.hasTy P v (.data d) = true) :
    ∃ xs, v = seqVal xs :=
  (seqVal_of_hasTy_le hT hc _ v (Nat.le_refl _) h).imp fun _ h => h.1

-- a sequence of unsigned integers is the list of their patterns
theorem ints_of_hasTy {ew : Nat} :
    ∀ (xs : List Value), (∀ x ∈ xs, Value.hasTy P x (.int ew false) = true) →
      ∃ ns : List Nat, xs = ns.map .int ∧ ∀ n ∈ ns, n < 2 ^ ew
  | [], _ => ⟨[], rfl, by simp⟩
  | x :: xs, h => by
    obtain ⟨n, rfl, hn⟩ := int_of_hasTy' (h x List.mem_cons_self)
    obtain ⟨ns, rfl, hns⟩ := ints_of_hasTy xs (fun y hy => h y (List.mem_cons_of_mem _ hy))
    exact ⟨n :: ns, rfl, by simp only [List.mem_cons, forall_eq_or_imp]; exact ⟨hn, hns⟩⟩

-- an induction that adds one element at the end, as a sequence is built
theorem snoc_induction {motive : List Value → Prop} (nil : motive [])
    (snoc : ∀ xs x, motive xs → motive (xs ++ [x])) : ∀ xs, motive xs := by
  intro xs
  rw [← List.reverse_reverse xs]
  generalize xs.reverse = r
  induction r with
  | nil => exact nil
  | cons x r ih => rw [List.reverse_cons]; exact snoc _ _ ih

/- arithmetic at a width -/

theorem bits_add_eq (w a b : Nat) : Bits.add w a b = (a + b) % 2 ^ w := by
  simp [Bits.add, Bits.bv, BitVec.toNat_add, BitVec.toNat_ofNat, Nat.add_mod]

theorem bits_sub_eq {w a b : Nat} (ha : a < 2 ^ w) (hb : b ≤ a) : Bits.sub w a b = a - b := by
  simp only [Bits.sub, Bits.bv, BitVec.toNat_sub, BitVec.toNat_ofNat]
  rw [Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt (by omega : b < 2 ^ w)]
  rw [show 2 ^ w - b + a = (a - b) + 2 ^ w by omega, Nat.add_mod_right, Nat.mod_eq_of_lt (by omega)]

theorem bits_le_eq {w a b : Nat} (ha : a < 2 ^ w) (hb : b < 2 ^ w) : Bits.le false w a b = decide (a ≤ b) := by
  simp [Bits.le, Bits.bv, BitVec.ule_eq_decide, BitVec.toNat_ofNat, Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb]

theorem bits_lt_eq {w a b : Nat} (ha : a < 2 ^ w) (hb : b < 2 ^ w) : Bits.lt false w a b = decide (a < b) := by
  simp [Bits.lt, Bits.bv, BitVec.ult_eq_decide, BitVec.toNat_ofNat, Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb]

theorem pow_pos' (w : Nat) : 0 < 2 ^ w := Nat.two_pow_pos w

/- the canonical functions, from the shape -/

theorem fnShaped_spec {fn : Nat} {sorts : List Ty} {result : Ty} {body : List Nat → Term}
    (h : fnShaped P fn sorts result body = true) :
    ∃ F b, P.functions[fn]? = some F ∧ F.params.map (·.2) = sorts ∧ (F.params.map (·.1)).Nodup ∧
      F.body = some b ∧ b = body (F.params.map (·.1)) := by
  unfold fnShaped at h
  split at h
  · rename_i F hF
    simp only [Bool.and_eq_true, beq_iff_eq, decide_eq_true_eq] at h
    obtain ⟨⟨⟨hs, _⟩, hnd⟩, hb⟩ := h
    split at hb
    · rename_i b hbody
      exact ⟨F, b, hF, hs, hnd, hbody, Term.eq_of_beq hb⟩
    · cases hb
  · cases h

-- one function's parameters, by sort
theorem params_one {F : Function} {t : Ty} (h : F.params.map (·.2) = [t]) : ∃ p, F.params = [(p, t)] := by
  match hp : F.params, h with
  | [(p, t')], h => simp at h; subst h; exact ⟨p, rfl⟩

theorem params_two {F : Function} {t u : Ty} (h : F.params.map (·.2) = [t, u]) :
    ∃ p q, F.params = [(p, t), (q, u)] := by
  match hp : F.params, h with
  | [(p, t'), (q, u')], h => simp at h; obtain ⟨rfl, rfl⟩ := h; exact ⟨p, q, rfl⟩

theorem params_three {F : Function} {t u v : Ty} (h : F.params.map (·.2) = [t, u, v]) :
    ∃ p q r, F.params = [(p, t), (q, u), (r, v)] := by
  match hp : F.params, h with
  | [(p, t'), (q, u'), (r, v')], h => simp at h; obtain ⟨rfl, rfl, rfl⟩ := h; exact ⟨p, q, r, rfl⟩

-- a call is its body over the argument values
theorem eval_call {fn : Nat} {F : Function} {b : Term} {ρ : Env} {stk : Stack} {ty : Ty} {args : List Term}
    {vs : List Value} {r : Value} (hF : P.functions[fn]? = some F) (hb : F.body = some b)
    (ha : EvalList P I ρ stk args vs) (hlen : vs.length = F.params.length)
    (hbody : Eval P I (Env.bind (F.params.map (·.1)) vs) [] b r) : Eval P I ρ stk (.app fn ty args) r :=
  .app hF hb ha hlen hbody

theorem bind_one (p : Nat) (v : Value) : Env.bind [p] [v] p = v := by simp [Env.bind]

theorem bind_two_fst {p q : Nat} (v u : Value) : Env.bind [p, q] [v, u] p = v := by simp [Env.bind]

theorem bind_two_snd {p q : Nat} (hne : p ≠ q) (v u : Value) : Env.bind [p, q] [v, u] q = u := by
  simp [Env.bind, List.lookup, beq_eq_false_iff_ne.mpr (Ne.symm hne)]

theorem bind_three_fst {p q r : Nat} (v u x : Value) : Env.bind [p, q, r] [v, u, x] p = v := by simp [Env.bind]

theorem bind_three_snd {p q r : Nat} (hpq : p ≠ q) (v u x : Value) : Env.bind [p, q, r] [v, u, x] q = u := by
  simp [Env.bind, List.lookup, beq_eq_false_iff_ne.mpr (Ne.symm hpq)]

theorem bind_three_thd {p q r : Nat} (hpr : p ≠ r) (hqr : q ≠ r) (v u x : Value) :
    Env.bind [p, q, r] [v, u, x] r = x := by
  simp [Env.bind, List.lookup, beq_eq_false_iff_ne.mpr (Ne.symm hpr), beq_eq_false_iff_ne.mpr (Ne.symm hqr)]

theorem Eval.to {ρ : Env} {stk : Stack} {t : Term} {v v' : Value} (h : Eval P I ρ stk t v) (e : v = v') :
    Eval P I ρ stk t v' := e ▸ h

theorem eval_var_of {ρ : Env} {stk : Stack} {x : Nat} {ty : Ty} {v : Value} (h : ρ x = v) :
    Eval P I ρ stk (.var x ty) v := h ▸ .var

theorem eval_init {ρ : Env} {stk : Stack} {d x : Nat} {a b : Value} (h : ρ x = .data 1 [a, b]) :
    Eval P I ρ stk (initOf d x) a :=
  .matchArm (eval_var_of h) rfl (.field rfl rfl)

theorem eval_last {ρ : Env} {stk : Stack} {d x : Nat} {e : Ty} {a b : Value} (h : ρ x = .data 1 [a, b]) :
    Eval P I ρ stk (lastOf d x e) b :=
  .matchArm (eval_var_of h) rfl (.field rfl rfl)

theorem eval_lenLit {ρ : Env} {stk : Stack} {w n : Nat} : Eval P I ρ stk (.int (lenTy w) n) (.int (n % 2 ^ w)) := .int

/- count -/

section
variable {d w c : Nat} {F : Function} {p : Nat}
  (hF : P.functions[c]? = some F) (hps : F.params = [(p, .data d)]) (hb : F.body = some (countBody d w c p))
include hF hps hb

theorem count_body : ∀ xs, Eval P I (Env.bind [p] [seqVal xs]) [] (countBody d w c p) (.int (xs.length % 2 ^ w)) := by
  refine snoc_induction ?_ ?_
  · exact .matchArm (eval_var_of (bind_one p _)) rfl (by simpa using (eval_lenLit (w := w) (n := 0)))
  · intro xs x ih
    have hv : Env.bind [p] [seqVal (xs ++ [x])] p = .data 1 [seqVal xs, x] := by simp [Env.bind]
    refine .matchArm (eval_var_of hv) rfl (.bin (eval_call hF hb (.cons (eval_init hv) .nil) (by simp [hps])
      (by simpa [hps] using ih)) eval_lenLit ?_)
    simp only [applyBin, lenTy, Ty.width, bits_add_eq, List.length_append, List.length_singleton,
      Option.some.injEq, Value.int.injEq]
    exact (Nat.add_mod _ _ _).symm

theorem eval_count {ρ : Env} {stk : Stack} {ty : Ty} {t : Term} {xs : List Value} (ht : Eval P I ρ stk t (seqVal xs)) :
    Eval P I ρ stk (.app c ty [t]) (.int (xs.length % 2 ^ w)) :=
  eval_call hF hb (.cons ht .nil) (by simp [hps]) (by simpa [hps] using count_body hF hps hb xs)

end

/- the rest, each over a canonical `count` -/

section
variable {d w c : Nat} {F : Function} {p : Nat}
  (hF : P.functions[c]? = some F) (hps : F.params = [(p, .data d)]) (hb : F.body = some (countBody d w c p))
include hF hps hb

theorem count_init {ρ : Env} {stk : Stack} {s : Nat} {ty : Ty} {xs : List Value} {x : Value}
    (h : ρ s = .data 1 [seqVal xs, x]) :
    Eval P I ρ stk (.app c ty [initOf d s]) (.int (xs.length % 2 ^ w)) :=
  eval_count hF hps hb (eval_init h)

-- every count along the way is below the top of the sort
theorem fits_body {f : Nat} {G : Function} {q : Nat} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d)]) (hg : G.body = some (fitsBody d w c f q)) :
    ∀ xs, Eval P I (Env.bind [q] [seqVal xs]) [] (fitsBody d w c f q) (.bool (decide (xs.length < 2 ^ w))) := by
  refine snoc_induction ?_ ?_
  · have : decide (([] : List Value).length < 2 ^ w) = true := by simp [Nat.two_pow_pos]
    rw [this]
    exact .matchArm (eval_var_of (bind_one q _)) rfl .bool
  · intro xs x ih
    have hv : Env.bind [q] [seqVal (xs ++ [x])] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hrec : Eval P I (Env.bind [q] [seqVal (xs ++ [x])]) [[seqVal xs, x]] (.app f .bool [initOf d q])
        (.bool (decide (xs.length < 2 ^ w))) :=
      eval_call hG hg (.cons (eval_init hv) .nil) (by simp [hqs]) (by simpa [hqs] using ih)
    by_cases hlt : xs.length < 2 ^ w
    · rw [show decide (xs.length < 2 ^ w) = true by simp [hlt]] at hrec
      refine .matchArm (eval_var_of hv) rfl (.iteTrue hrec (.bin (count_init hF hps hb hv) eval_lenLit ?_))
      have h1 : (2 ^ w - 1) % 2 ^ w = 2 ^ w - 1 := Nat.mod_eq_of_lt (by have := Nat.two_pow_pos w; omega)
      simp only [applyBin, lenTy, Ty.width, Ty.signed, h1, Nat.mod_eq_of_lt hlt,
        bits_lt_eq hlt (by have := Nat.two_pow_pos w; omega : 2 ^ w - 1 < 2 ^ w), List.length_append,
        List.length_singleton, Option.some.injEq, Value.bool.injEq, decide_eq_decide]
      omega
    · rw [show decide (xs.length < 2 ^ w) = false by simp [hlt]] at hrec
      have : decide ((xs ++ [x]).length < 2 ^ w) = false := by simp; omega
      rw [this]
      exact .matchArm (eval_var_of hv) rfl (.iteFalse hrec .bool)

theorem count_test {ρ : Env} {stk : Stack} {s i : Nat} {xs : List Value} {x : Value} {n : Nat}
    (hs : ρ s = .data 1 [seqVal xs, x]) (hi : ρ i = .int n) :
    Eval P I ρ stk (.bin .eq .bool (lenTy w) (.var i (lenTy w)) (.app c (lenTy w) [initOf d s]))
      (.bool (n == xs.length % 2 ^ w)) :=
  .bin (eval_var_of hi) (count_init hF hps hb hs) (by simp [applyBin])

theorem count_le {ρ : Env} {stk : Stack} {s k : Nat} {xs : List Value} {x : Value} {n : Nat}
    (hs : ρ s = .data 1 [seqVal xs, x]) (hk : ρ k = .int n) (hn : n < 2 ^ w) (hlen : xs.length < 2 ^ w) :
    Eval P I ρ stk (.bin .le .bool (lenTy w) (.var k (lenTy w)) (.app c (lenTy w) [initOf d s]))
      (.bool (decide (n ≤ xs.length))) :=
  .bin (eval_var_of hk) (count_init hF hps hb hs)
    (by simp only [applyBin, lenTy, Ty.width, Ty.signed, Nat.mod_eq_of_lt hlen, bits_le_eq hn hlen])

-- an element: the last one where the index is the length of what precedes it
theorem get_value {g : Nat} {G : Function} {q r : Nat} {e : Ty} (hG : P.functions[g]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hne : q ≠ r) (hg : G.body = some (getBody d w c g e q r)) :
    ∀ xs, xs.length < 2 ^ w → ∀ i v, xs[i]? = some v →
      Eval P I (Env.bind [q, r] [seqVal xs, .int i]) [] (getBody d w c g e q r) v := by
  refine snoc_induction ?_ ?_
  · intro _ i v h; simp at h
  · intro xs x ih hlen i v hv
    have hs : Env.bind [q, r] [seqVal (xs ++ [x]), .int i] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hi : Env.bind [q, r] [seqVal (xs ++ [x]), .int i] r = .int i := bind_two_snd hne _ _
    have hl : xs.length < 2 ^ w := by simp at hlen; omega
    have ht := count_test (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hi
    rw [Nat.mod_eq_of_lt hl] at ht
    by_cases heq : i = xs.length
    · subst heq
      simp at hv; subst hv
      rw [show (xs.length == xs.length) = true by simp] at ht
      exact .matchArm (eval_var_of hs) rfl (.iteTrue ht (eval_last hs))
    · rw [show (i == xs.length) = false by simp [heq]] at ht
      have hlt : i < xs.length := by
        have := (List.getElem?_eq_some_iff.mp hv).1; simp at this; omega
      rw [List.getElem?_append_left hlt] at hv
      refine .matchArm (eval_var_of hs) rfl (.iteFalse ht ?_)
      exact eval_call hG hg (.cons (eval_init hs) (.cons (eval_var_of hi) .nil)) (by simp [hqs])
        (by simpa [hqs] using ih hl i v hv)

theorem get_defined {g : Nat} {G : Function} {q r : Nat} {e : Ty} (hG : P.functions[g]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hne : q ≠ r) (hg : G.body = some (getBody d w c g e q r)) :
    ∀ xs i, i < 2 ^ w → i < xs.length →
      ∃ v, Eval P I (Env.bind [q, r] [seqVal xs, .int i]) [] (getBody d w c g e q r) v := by
  refine snoc_induction ?_ ?_
  · intro i _ h; simp at h
  · intro xs x ih i hiw hlen
    have hs : Env.bind [q, r] [seqVal (xs ++ [x]), .int i] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hi : Env.bind [q, r] [seqVal (xs ++ [x]), .int i] r = .int i := bind_two_snd hne _ _
    have ht := count_test (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hi
    by_cases heq : i = xs.length % 2 ^ w
    · rw [show (i == xs.length % 2 ^ w) = true by simp [heq]] at ht
      exact ⟨x, .matchArm (eval_var_of hs) rfl (.iteTrue ht (eval_last hs))⟩
    · rw [show (i == xs.length % 2 ^ w) = false by simp [heq]] at ht
      have hlt : i < xs.length := by
        simp at hlen
        by_cases h : i = xs.length
        · subst h; exact absurd (Nat.mod_eq_of_lt hiw).symm heq
        · omega
      obtain ⟨v, hv⟩ := ih i hiw hlt
      exact ⟨v, .matchArm (eval_var_of hs) rfl (.iteFalse ht (eval_call hG hg
        (.cons (eval_init hs) (.cons (eval_var_of hi) .nil)) (by simp [hqs]) (by simpa [hqs] using hv)))⟩

-- one element replaced, found as `get` finds it
theorem set_value {f : Nat} {G : Function} {q r t : Nat} {e : Ty} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w), (t, e)]) (hqr : q ≠ r) (hqt : q ≠ t) (hrt : r ≠ t)
    (hg : G.body = some (setBody d w c f e q r t)) :
    ∀ xs, xs.length < 2 ^ w → ∀ i y, i < xs.length →
      Eval P I (Env.bind [q, r, t] [seqVal xs, .int i, y]) [] (setBody d w c f e q r t) (seqVal (xs.set i y)) := by
  refine snoc_induction ?_ ?_
  · intro _ i y h; simp at h
  · intro xs x ih hlen i y hi
    have hs : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hiv : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] r = .int i := bind_three_snd hqr _ _ _
    have hyv : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] t = y := bind_three_thd hqt hrt _ _ _
    have hl : xs.length < 2 ^ w := by simp at hlen; omega
    have ht := count_test (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hiv
    rw [Nat.mod_eq_of_lt hl] at ht
    by_cases heq : i = xs.length
    · subst heq
      rw [show (xs.length == xs.length) = true by simp] at ht
      have : (xs ++ [x]).set xs.length y = xs ++ [y] := by simp
      rw [this]
      exact Eval.to (.matchArm (eval_var_of hs) rfl (.iteTrue ht (.ctor (.cons (eval_init hs) (.cons (eval_var_of hyv) .nil)))))
        (by simp)
    · rw [show (i == xs.length) = false by simp [heq]] at ht
      have hlt : i < xs.length := by simp at hi; omega
      have : (xs ++ [x]).set i y = xs.set i y ++ [x] := List.set_append_left _ _ hlt
      rw [this]
      refine Eval.to (v := .data 1 [seqVal (xs.set i y), x])
        (.matchArm (eval_var_of hs) rfl (.iteFalse ht (.ctor (.cons ?_ (.cons (eval_last hs) .nil))))) (by simp)
      exact eval_call hG hg (.cons (eval_init hs) (.cons (eval_var_of hiv) (.cons (eval_var_of hyv) .nil)))
        (by simp [hqs]) (by simpa [hqs] using ih hl i y hlt)

theorem set_defined {f : Nat} {G : Function} {q r t : Nat} {e : Ty} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w), (t, e)]) (hqr : q ≠ r) (hqt : q ≠ t) (hrt : r ≠ t)
    (hg : G.body = some (setBody d w c f e q r t)) :
    ∀ xs i y, i < 2 ^ w → i < xs.length →
      ∃ v, Eval P I (Env.bind [q, r, t] [seqVal xs, .int i, y]) [] (setBody d w c f e q r t) v := by
  refine snoc_induction ?_ ?_
  · intro i _ _ h; simp at h
  · intro xs x ih i y hiw hlen
    have hs : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hiv : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] r = .int i := bind_three_snd hqr _ _ _
    have hyv : Env.bind [q, r, t] [seqVal (xs ++ [x]), .int i, y] t = y := bind_three_thd hqt hrt _ _ _
    have ht := count_test (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hiv
    by_cases heq : i = xs.length % 2 ^ w
    · rw [show (i == xs.length % 2 ^ w) = true by simp [heq]] at ht
      exact ⟨_, .matchArm (eval_var_of hs) rfl (.iteTrue ht (.ctor (.cons (eval_init hs) (.cons (eval_var_of hyv) .nil))))⟩
    · rw [show (i == xs.length % 2 ^ w) = false by simp [heq]] at ht
      have hlt : i < xs.length := by
        simp at hlen
        by_cases h : i = xs.length
        · subst h; exact absurd (Nat.mod_eq_of_lt hiw).symm heq
        · omega
      obtain ⟨v, hv⟩ := ih i y hiw hlt
      exact ⟨_, .matchArm (eval_var_of hs) rfl (.iteFalse ht (.ctor (.cons (eval_call hG hg
        (.cons (eval_init hs) (.cons (eval_var_of hiv) (.cons (eval_var_of hyv) .nil))) (by simp [hqs])
        (by simpa [hqs] using hv)) (.cons (eval_last hs) .nil))))⟩

-- the first `n`
theorem take_value {f : Nat} {G : Function} {q r : Nat} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hne : q ≠ r) (hg : G.body = some (takeBody d w c f q r)) :
    ∀ xs, xs.length < 2 ^ w → ∀ n, n < 2 ^ w →
      Eval P I (Env.bind [q, r] [seqVal xs, .int n]) [] (takeBody d w c f q r) (seqVal (xs.take n)) := by
  refine snoc_induction ?_ ?_
  · intro _ n _
    have hs : Env.bind [q, r] [seqVal [], .int n] q = .data 0 [] := by simp [Env.bind]
    exact Eval.to (.matchArm (eval_var_of hs) rfl (.ctor .nil)) (by simp)
  · intro xs x ih hlen n hn
    have hs : Env.bind [q, r] [seqVal (xs ++ [x]), .int n] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hk : Env.bind [q, r] [seqVal (xs ++ [x]), .int n] r = .int n := bind_two_snd hne _ _
    have hl : xs.length < 2 ^ w := by simp at hlen; omega
    have ht := count_le (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hk hn hl
    by_cases hle : n ≤ xs.length
    · rw [show decide (n ≤ xs.length) = true by simp [hle]] at ht
      rw [List.take_append_of_le_length hle]
      exact .matchArm (eval_var_of hs) rfl (.iteTrue ht (eval_call hG hg
        (.cons (eval_init hs) (.cons (eval_var_of hk) .nil)) (by simp [hqs]) (by simpa [hqs] using ih hl n hn)))
    · rw [show decide (n ≤ xs.length) = false by simp [hle]] at ht
      rw [List.take_of_length_le (by simp; omega)]
      have : Env.bind [q, r] [seqVal (xs ++ [x]), .int n] q = seqVal (xs ++ [x]) := by simp [Env.bind]
      exact .matchArm (eval_var_of hs) rfl (.iteFalse ht (eval_var_of this))

-- all but the first `k`
theorem drop_value {f : Nat} {G : Function} {q r : Nat} {e : Ty} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hne : q ≠ r) (hg : G.body = some (dropBody d w c f e q r)) :
    ∀ xs, xs.length < 2 ^ w → ∀ k, k < 2 ^ w →
      Eval P I (Env.bind [q, r] [seqVal xs, .int k]) [] (dropBody d w c f e q r) (seqVal (xs.drop k)) := by
  refine snoc_induction ?_ ?_
  · intro _ k _
    have hs : Env.bind [q, r] [seqVal [], .int k] q = .data 0 [] := by simp [Env.bind]
    exact Eval.to (.matchArm (eval_var_of hs) rfl (.ctor .nil)) (by simp)
  · intro xs x ih hlen k hk
    have hs : Env.bind [q, r] [seqVal (xs ++ [x]), .int k] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hkv : Env.bind [q, r] [seqVal (xs ++ [x]), .int k] r = .int k := bind_two_snd hne _ _
    have hl : xs.length < 2 ^ w := by simp at hlen; omega
    have ht := count_le (I := I) (stk := [[seqVal xs, x]]) hF hps hb hs hkv hk hl
    by_cases hle : k ≤ xs.length
    · rw [show decide (k ≤ xs.length) = true by simp [hle]] at ht
      rw [List.drop_append_of_le_length hle]
      exact Eval.to (.matchArm (eval_var_of hs) rfl (.iteTrue ht (.ctor (.cons (eval_call hG hg
        (.cons (eval_init hs) (.cons (eval_var_of hkv) .nil)) (by simp [hqs]) (by simpa [hqs] using ih hl k hk))
        (.cons (eval_last hs) .nil))))) (by simp)
    · rw [show decide (k ≤ xs.length) = false by simp [hle]] at ht
      rw [List.drop_eq_nil_of_le (by simp; omega)]
      exact .matchArm (eval_var_of hs) rfl (.iteFalse ht (.ctor .nil))

-- dropping none, whatever the length
theorem drop_zero {f : Nat} {G : Function} {q r : Nat} {e : Ty} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hne : q ≠ r) (hg : G.body = some (dropBody d w c f e q r)) :
    ∀ xs, Eval P I (Env.bind [q, r] [seqVal xs, .int 0]) [] (dropBody d w c f e q r) (seqVal xs) := by
  refine snoc_induction ?_ ?_
  · have hs : Env.bind [q, r] [seqVal [], .int 0] q = .data 0 [] := by simp [Env.bind]
    exact .matchArm (eval_var_of hs) rfl (.ctor .nil)
  · intro xs x ih
    have hs : Env.bind [q, r] [seqVal (xs ++ [x]), .int 0] q = .data 1 [seqVal xs, x] := by simp [Env.bind]
    have hkv : Env.bind [q, r] [seqVal (xs ++ [x]), .int 0] r = .int 0 := bind_two_snd hne _ _
    have ht : Eval P I (Env.bind [q, r] [seqVal (xs ++ [x]), .int 0]) [[seqVal xs, x]]
        (.bin .le .bool (lenTy w) (.var r (lenTy w)) (.app c (lenTy w) [initOf d q])) (.bool true) :=
      .bin (eval_var_of hkv) (count_init hF hps hb hs) (by
        simp only [applyBin, lenTy, Ty.width, Ty.signed,
          bits_le_eq (Nat.two_pow_pos w) (Nat.mod_lt _ (Nat.two_pow_pos w)), Nat.zero_le, decide_true])
    exact Eval.to (.matchArm (eval_var_of hs) rfl (.iteTrue ht (.ctor (.cons (eval_call hG hg
      (.cons (eval_init hs) (.cons (eval_var_of hkv) .nil)) (by simp [hqs]) (by simpa [hqs] using ih))
      (.cons (eval_last hs) .nil))))) (by simp)

-- one element appended below the top, else the sequence as it was
theorem grow_value {q r : Nat} {e : Ty} (hne : q ≠ r) (xs : List Value) (v : Value) :
    Eval P I (Env.bind [q, r] [seqVal xs, v]) [] (growBody d w c e q r)
      (seqVal (if xs.length % 2 ^ w < 2 ^ w - 1 then xs ++ [v] else xs)) := by
  have hs : Env.bind [q, r] [seqVal xs, v] q = seqVal xs := bind_two_fst _ _
  have hx : Env.bind [q, r] [seqVal xs, v] r = v := bind_two_snd hne _ _
  have hpow := Nat.two_pow_pos w
  have htop : (2 ^ w - 1) % 2 ^ w = 2 ^ w - 1 := Nat.mod_eq_of_lt (by omega)
  have htest : Eval P I (Env.bind [q, r] [seqVal xs, v]) []
      (.bin .lt .bool (lenTy w) (.app c (lenTy w) [.var q (.data d)]) (.int (lenTy w) (2 ^ w - 1)))
      (.bool (decide (xs.length % 2 ^ w < 2 ^ w - 1))) := by
    refine .bin (eval_count hF hps hb (eval_var_of hs)) eval_lenLit ?_
    simp only [applyBin, lenTy, Ty.width, Ty.signed, htop,
      bits_lt_eq (Nat.mod_lt _ hpow) (by omega : 2 ^ w - 1 < 2 ^ w)]
  by_cases hlt : xs.length % 2 ^ w < 2 ^ w - 1
  · rw [if_pos hlt, seqVal_snoc]
    rw [show decide (xs.length % 2 ^ w < 2 ^ w - 1) = true by simp [hlt]] at htest
    exact .iteTrue htest (.ctor (.cons (eval_var_of hs) (.cons (eval_var_of hx) .nil)))
  · rw [if_neg hlt]
    rw [show decide (xs.length % 2 ^ w < 2 ^ w - 1) = false by simp [hlt]] at htest
    exact .iteFalse htest (eval_var_of hs)

end

-- two runs together, one of `b`'s pushes at a time
theorem cat_value {d f : Nat} {e : Ty} {G : Function} {q r : Nat} (hG : P.functions[f]? = some G)
    (hqs : G.params = [(q, .data d), (r, .data d)]) (hne : q ≠ r) (hg : G.body = some (catBody d f e q r)) (xs : List Value) :
    ∀ ys, Eval P I (Env.bind [q, r] [seqVal xs, seqVal ys]) [] (catBody d f e q r) (seqVal (xs ++ ys)) := by
  refine snoc_induction ?_ ?_
  · have hs : Env.bind [q, r] [seqVal xs, seqVal []] r = .data 0 [] := by rw [bind_two_snd hne]; rfl
    have ha : Env.bind [q, r] [seqVal xs, seqVal []] q = seqVal xs := bind_two_fst _ _
    exact Eval.to (.matchArm (eval_var_of hs) rfl (eval_var_of ha)) (by simp)
  · intro ys y ih
    have hs : Env.bind [q, r] [seqVal xs, seqVal (ys ++ [y])] r = .data 1 [seqVal ys, y] := by
      rw [bind_two_snd hne]; simp
    have ha : Env.bind [q, r] [seqVal xs, seqVal (ys ++ [y])] q = seqVal xs := bind_two_fst _ _
    exact Eval.to (.matchArm (eval_var_of hs) rfl (.ctor (.cons (eval_call hG hg
      (.cons (eval_var_of ha) (.cons (eval_init hs) .nil)) (by simp [hqs]) (by simpa [hqs] using ih))
      (.cons (eval_last hs) .nil)))) (by rw [← List.append_assoc, seqVal_snoc])

/- the order on sequences of unsigned integers -/

-- element by element, then by length
def lexLt : List Nat → List Nat → Bool
  | [], [] => false
  | [], _ :: _ => true
  | _ :: _, [] => false
  | x :: xs, y :: ys => if x < y then true else if x = y then lexLt xs ys else false

theorem lexLt_irrefl : ∀ (xs : List Nat), lexLt xs xs = false
  | [] => rfl
  | x :: xs => by simp [lexLt, lexLt_irrefl xs]

theorem lexLt_trans : ∀ (xs ys zs : List Nat), lexLt xs ys = true → lexLt ys zs = true → lexLt xs zs = true
  | [], [], _, h, _ => by simp [lexLt] at h
  | [], _ :: _, [], _, h => by simp [lexLt] at h
  | [], _ :: _, _ :: _, _, _ => rfl
  | _ :: _, [], _, h, _ => by simp [lexLt] at h
  | _ :: _, _ :: _, [], _, h => by simp [lexLt] at h
  | x :: xs, y :: ys, z :: zs, h1, h2 => by
    simp only [lexLt] at h1 h2 ⊢
    by_cases hxy : x < y
    · by_cases hyz : y < z
      · simp [show x < z by omega]
      · by_cases hyz' : y = z
        · subst hyz'; simp [hxy]
        · simp [hyz, hyz'] at h2
    · by_cases hxy' : x = y
      · subst hxy'
        by_cases hyz : x < z
        · simp [hyz]
        · by_cases hyz' : x = z
          · subst hyz'; simp at h1 h2 ⊢; exact lexLt_trans xs ys zs h1 h2
          · simp [hyz, hyz'] at h2
      · simp [hxy, hxy'] at h1

theorem lexLt_asymm : ∀ (xs ys : List Nat), lexLt xs ys = true → lexLt ys xs = false
  | [], [], h => by simp [lexLt] at h
  | [], _ :: _, _ => rfl
  | _ :: _, [], h => by simp [lexLt] at h
  | x :: xs, y :: ys, h => by
    simp only [lexLt] at h ⊢
    by_cases hxy : x < y
    · simp [show ¬ y < x by omega, show y ≠ x by omega]
    · by_cases hxy' : x = y
      · subst hxy'; simp at h ⊢; exact lexLt_asymm xs ys h
      · simp [hxy, hxy'] at h

theorem lexLt_total : ∀ (xs ys : List Nat), lexLt xs ys = false → lexLt ys xs = false → xs = ys
  | [], [], _, _ => rfl
  | [], _ :: _, h, _ => by simp [lexLt] at h
  | _ :: _, [], _, h => by simp [lexLt] at h
  | x :: xs, y :: ys, h1, h2 => by
    simp only [lexLt] at h1 h2
    by_cases hxy : x < y
    · simp [hxy] at h1
    · by_cases hyx : y < x
      · simp [hyx] at h2
      · have : x = y := by omega
        subst this
        simp at h1 h2
        rw [lexLt_total xs ys h1 h2]

section
variable {d w c : Nat} {F : Function} {p : Nat}
  (hF : P.functions[c]? = some F) (hps : F.params = [(p, .data d)]) (hb : F.body = some (countBody d w c p))
  {g : Nat} {G : Function} {q r : Nat} {ew : Nat}
  (hG : P.functions[g]? = some G) (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hqr : q ≠ r)
  (hg : G.body = some (getBody d w c g (.int ew false) q r))
include hF hps hb hG hqs hqr hg

-- an element read by a call, in call form
theorem get_call {ρ : Env} {stk : Stack} {t u : Term} {xs : List Value} {i : Nat} {v : Value}
    (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int i)) (hlen : xs.length < 2 ^ w)
    (hv : xs[i]? = some v) : Eval P I ρ stk (.app g (.int ew false) [t, u]) v :=
  eval_call hG hg (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using get_value hF hps hb hG hqs hqr hg xs hlen i v hv)

theorem less_body {f : Nat} {H : Function} {a b k : Nat} (hH : P.functions[f]? = some H)
    (hhs : H.params = [(a, .data d), (b, .data d), (k, lenTy w)]) (hab : a ≠ b) (hak : a ≠ k) (hbk : b ≠ k)
    (hh : H.body = some (lessBody d w c g f ew a b k)) {ns ms : List Nat} (hns : ns.length < 2 ^ w)
    (hms : ms.length < 2 ^ w) (hne : ∀ x ∈ ns, x < 2 ^ ew) (hme : ∀ y ∈ ms, y < 2 ^ ew) :
    ∀ (i : Nat), i < 2 ^ w →
      Eval P I (Env.bind [a, b, k] [seqVal (ns.map .int), seqVal (ms.map .int), .int i]) []
        (lessBody d w c g f ew a b k) (.bool (lexLt (ns.drop i) (ms.drop i))) := by
    intro i hi
    have va : Env.bind [a, b, k] [seqVal (ns.map .int), seqVal (ms.map .int), .int i] a = seqVal (ns.map .int) :=
      bind_three_fst _ _ _
    have vb : Env.bind [a, b, k] [seqVal (ns.map .int), seqVal (ms.map .int), .int i] b = seqVal (ms.map .int) :=
      bind_three_snd hab _ _ _
    have vk : Env.bind [a, b, k] [seqVal (ns.map .int), seqVal (ms.map .int), .int i] k = .int i :=
      bind_three_thd hak hbk _ _ _
    have ca := eval_count (I := I) (stk := []) (ty := lenTy w) hF hps hb (eval_var_of (ty := .data d) va)
    have cb := eval_count (I := I) (stk := []) (ty := lenTy w) hF hps hb (eval_var_of (ty := .data d) vb)
    simp only [List.length_map, Nat.mod_eq_of_lt hns, Nat.mod_eq_of_lt hms] at ca cb
    have ta : Eval P I _ [] (.bin .lt .bool (lenTy w) (.var k (lenTy w)) (.app c (lenTy w) [.var a (.data d)]))
        (.bool (decide (i < ns.length))) :=
      .bin (eval_var_of vk) ca (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_lt_eq hi hns])
    have tb : Eval P I _ [] (.bin .lt .bool (lenTy w) (.var k (lenTy w)) (.app c (lenTy w) [.var b (.data d)]))
        (.bool (decide (i < ms.length))) :=
      .bin (eval_var_of vk) cb (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_lt_eq hi hms])
    by_cases hia : i < ns.length
    · rw [show decide (i < ns.length) = true by simp [hia]] at ta
      by_cases hib : i < ms.length
      · rw [show decide (i < ms.length) = true by simp [hib]] at tb
        have hx := hne _ (List.getElem_mem hia)
        have hy := hme _ (List.getElem_mem hib)
        have ga := get_call (I := I) (stk := []) hF hps hb hG hqs hqr hg (eval_var_of (ty := .data d) va)
          (eval_var_of (ty := lenTy w) vk)
          (by simpa using hns) (by simp [List.getElem?_map, hia] : (ns.map Value.int)[i]? = some (.int ns[i]))
        have gb := get_call (I := I) (stk := []) hF hps hb hG hqs hqr hg (eval_var_of (ty := .data d) vb)
          (eval_var_of (ty := lenTy w) vk)
          (by simpa using hms) (by simp [List.getElem?_map, hib] : (ms.map Value.int)[i]? = some (.int ms[i]))
        have hda : ns.drop i = ns[i] :: ns.drop (i + 1) := List.drop_eq_getElem_cons hia
        have hdb : ms.drop i = ms[i] :: ms.drop (i + 1) := List.drop_eq_getElem_cons hib
        have tl : Eval P I _ [] (.bin .lt .bool (.int ew false) (.app g (.int ew false) [.var a (.data d), .var k (lenTy w)])
            (.app g (.int ew false) [.var b (.data d), .var k (lenTy w)])) (.bool (decide (ns[i] < ms[i]))) :=
          .bin ga gb (by simp [applyBin, Ty.width, Ty.signed, bits_lt_eq hx hy])
        rw [hda, hdb]
        by_cases hlt : ns[i] < ms[i]
        · rw [show decide (ns[i] < ms[i]) = true by simp [hlt]] at tl
          exact Eval.to (.iteTrue ta (.iteTrue tb (.iteTrue tl .bool))) (by simp [lexLt, hlt])
        · rw [show decide (ns[i] < ms[i]) = false by simp [hlt]] at tl
          have te : Eval P I _ [] (.bin .eq .bool (.int ew false) (.app g (.int ew false) [.var a (.data d), .var k (lenTy w)])
              (.app g (.int ew false) [.var b (.data d), .var k (lenTy w)])) (.bool (ns[i] == ms[i])) :=
            .bin ga gb (by simp [applyBin])
          by_cases heq : ns[i] = ms[i]
          · rw [show (ns[i] == ms[i]) = true by simp [heq]] at te
            -- the rest from the next index on
            have hstep : i + 1 < 2 ^ w := by omega
            have hadd : Eval P I (Env.bind [a, b, k] [seqVal (ns.map .int), seqVal (ms.map .int), .int i]) []
                (.bin .add (lenTy w) (lenTy w) (.var k (lenTy w)) (.int (lenTy w) 1)) (.int (i + 1)) :=
              .bin (eval_var_of vk) eval_lenLit (by
                simp only [applyBin, lenTy, Ty.width, bits_add_eq, Option.some.injEq, Value.int.injEq]
                rw [Nat.add_mod, Nat.mod_mod, ← Nat.add_mod, Nat.mod_eq_of_lt hstep])
            refine Eval.to (.iteTrue ta (.iteTrue tb (.iteFalse tl (.iteTrue te (eval_call hH hh
              (.cons (eval_var_of va) (.cons (eval_var_of vb) (.cons hadd .nil))) (by simp [hhs])
              (by simpa [hhs] using less_body hH hhs hab hak hbk hh hns hms hne hme (i + 1) hstep))))))
              ?_
            simp [lexLt, hlt, heq]
          · rw [show (ns[i] == ms[i]) = false by simp [heq]] at te
            exact Eval.to (.iteTrue ta (.iteTrue tb (.iteFalse tl (.iteFalse te .bool)))) (by simp [lexLt, hlt, heq])
      · rw [show decide (i < ms.length) = false by simp [hib]] at tb
        rw [List.drop_eq_getElem_cons hia, List.drop_eq_nil_of_le (by omega : ms.length ≤ i)]
        exact Eval.to (.iteTrue ta (.iteFalse tb .bool)) (by simp [lexLt])
    · rw [show decide (i < ns.length) = false by simp [hia]] at ta
      rw [List.drop_eq_nil_of_le (by omega : ns.length ≤ i)]
      refine Eval.to (.iteFalse ta tb) ?_
      by_cases hib : i < ms.length
      · rw [List.drop_eq_getElem_cons hib]; simp [lexLt, hib]
      · rw [List.drop_eq_nil_of_le (by omega : ms.length ≤ i)]; simp [lexLt, hib]
termination_by i => ns.length - i

end

/- where two sequences first differ -/

-- `==` on two values is whether they are one, at any sort
theorem applyBin_eq_val (ty aty : Ty) (v u : Value) : applyBin .eq ty aty v u = some (.bool (decide (v = u))) := by
  cases v <;> cases u <;> simp only [applyBin, Option.some.injEq, Value.bool.injEq, reduceCtorEq, decide_false]
  all_goals first | rfl | (rename_i a b; by_cases h : a = b <;> simp [h])

-- the length of the longest common prefix
def firstDiff : List Value → List Value → Nat
  | x :: xs, y :: ys => if x = y then firstDiff xs ys + 1 else 0
  | _, _ => 0

theorem firstDiff_le_left : ∀ (xs ys : List Value), firstDiff xs ys ≤ xs.length
  | [], _ => by simp [firstDiff]
  | _ :: _, [] => by simp [firstDiff]
  | x :: xs, y :: ys => by
    have := firstDiff_le_left xs ys
    simp only [firstDiff, List.length_cons]; split <;> omega

theorem firstDiff_le_right : ∀ (xs ys : List Value), firstDiff xs ys ≤ ys.length
  | [], _ => by simp [firstDiff]
  | _ :: _, [] => by simp [firstDiff]
  | x :: xs, y :: ys => by
    have := firstDiff_le_right xs ys
    simp only [firstDiff, List.length_cons]; split <;> omega

theorem firstDiff_self : ∀ (xs : List Value), firstDiff xs xs = xs.length
  | [] => rfl
  | x :: xs => by simp [firstDiff, firstDiff_self xs]

theorem firstDiff_eq : ∀ (xs ys : List Value), xs.length = ys.length → firstDiff xs ys = xs.length → xs = ys
  | [], [], _, _ => rfl
  | [], _ :: _, h, _ => by simp at h
  | _ :: _, [], h, _ => by simp at h
  | x :: xs, y :: ys, hl, hf => by
    simp only [firstDiff, List.length_cons] at hl hf
    split at hf
    · rename_i hxy
      rw [hxy, firstDiff_eq xs ys (by omega) (by omega)]
    · omega

theorem firstDiff_differ : ∀ (xs ys : List Value) (v u : Value), xs[firstDiff xs ys]? = some v →
    ys[firstDiff xs ys]? = some u → v ≠ u
  | [], _, _, _, h, _ => by simp [firstDiff] at h
  | _ :: _, [], _, _, _, h => by simp [firstDiff] at h
  | x :: xs, y :: ys, v, u, hv, hu => by
    simp only [firstDiff] at hv hu
    split at hv
    · rename_i hxy
      simp only [hxy, ↓reduceIte, List.getElem?_cons_succ] at hu
      simp only [List.getElem?_cons_succ] at hv
      exact firstDiff_differ xs ys v u hv hu
    · rename_i hxy
      simp only [hxy, ↓reduceIte] at hu
      simp at hv hu
      rw [← hv, ← hu]; exact hxy

section
variable {d w c : Nat} {F : Function} {p : Nat}
  (hF : P.functions[c]? = some F) (hps : F.params = [(p, .data d)]) (hb : F.body = some (countBody d w c p))
  {g : Nat} {G : Function} {q r : Nat} {e : Ty}
  (hG : P.functions[g]? = some G) (hqs : G.params = [(q, .data d), (r, lenTy w)]) (hqr : q ≠ r)
  (hg : G.body = some (getBody d w c g e q r))
include hF hps hb hG hqs hqr hg

theorem mismatch_body {f : Nat} {H : Function} {a b k : Nat} (hH : P.functions[f]? = some H)
    (hhs : H.params = [(a, .data d), (b, .data d), (k, lenTy w)]) (hab : a ≠ b) (hak : a ≠ k) (hbk : b ≠ k)
    (hh : H.body = some (mismatchBody d w c g f e a b k)) {xs ys : List Value} (hxs : xs.length < 2 ^ w)
    (hys : ys.length < 2 ^ w) :
    ∀ (i : Nat), i < 2 ^ w →
      Eval P I (Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i]) []
        (mismatchBody d w c g f e a b k) (.int (i + firstDiff (xs.drop i) (ys.drop i))) := by
    intro i hi
    have va : Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i] a = seqVal xs := bind_three_fst _ _ _
    have vb : Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i] b = seqVal ys := bind_three_snd hab _ _ _
    have vk : Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i] k = .int i := bind_three_thd hak hbk _ _ _
    have ca := eval_count (I := I) (stk := []) (ty := lenTy w) hF hps hb (eval_var_of (ty := .data d) va)
    have cb := eval_count (I := I) (stk := []) (ty := lenTy w) hF hps hb (eval_var_of (ty := .data d) vb)
    simp only [Nat.mod_eq_of_lt hxs, Nat.mod_eq_of_lt hys] at ca cb
    have ta : Eval P I _ [] (.bin .lt .bool (lenTy w) (.var k (lenTy w)) (.app c (lenTy w) [.var a (.data d)]))
        (.bool (decide (i < xs.length))) :=
      .bin (eval_var_of vk) ca (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_lt_eq hi hxs])
    have tb : Eval P I _ [] (.bin .lt .bool (lenTy w) (.var k (lenTy w)) (.app c (lenTy w) [.var b (.data d)]))
        (.bool (decide (i < ys.length))) :=
      .bin (eval_var_of vk) cb (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_lt_eq hi hys])
    have here : Eval P I (Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i]) [] (.var k (lenTy w)) (.int i) :=
      eval_var_of vk
    by_cases hia : i < xs.length
    · rw [show decide (i < xs.length) = true by simp [hia]] at ta
      by_cases hib : i < ys.length
      · rw [show decide (i < ys.length) = true by simp [hib]] at tb
        have ga : Eval P I _ [] (.app g e [.var a (.data d), .var k (lenTy w)]) xs[i] :=
          eval_call hG hg (.cons (eval_var_of va) (.cons (eval_var_of vk) .nil)) (by simp [hqs])
            (by simpa [hqs] using get_value hF hps hb hG hqs hqr hg xs hxs i _ (List.getElem?_eq_getElem hia))
        have gb : Eval P I _ [] (.app g e [.var b (.data d), .var k (lenTy w)]) ys[i] :=
          eval_call hG hg (.cons (eval_var_of vb) (.cons (eval_var_of vk) .nil)) (by simp [hqs])
            (by simpa [hqs] using get_value hF hps hb hG hqs hqr hg ys hys i _ (List.getElem?_eq_getElem hib))
        have te : Eval P I _ [] (.bin .eq .bool e (.app g e [.var a (.data d), .var k (lenTy w)])
            (.app g e [.var b (.data d), .var k (lenTy w)])) (.bool (decide (xs[i] = ys[i]))) :=
          .bin ga gb (applyBin_eq_val _ _ _ _)
        have hda : xs.drop i = xs[i] :: xs.drop (i + 1) := List.drop_eq_getElem_cons hia
        have hdb : ys.drop i = ys[i] :: ys.drop (i + 1) := List.drop_eq_getElem_cons hib
        rw [hda, hdb]
        by_cases heq : xs[i] = ys[i]
        · rw [show decide (xs[i] = ys[i]) = true by simp [heq]] at te
          have hstep : i + 1 < 2 ^ w := by omega
          have hadd : Eval P I (Env.bind [a, b, k] [seqVal xs, seqVal ys, .int i]) []
              (.bin .add (lenTy w) (lenTy w) (.var k (lenTy w)) (.int (lenTy w) 1)) (.int (i + 1)) :=
            .bin (eval_var_of vk) eval_lenLit (by
              simp only [applyBin, lenTy, Ty.width, bits_add_eq, Option.some.injEq, Value.int.injEq]
              rw [Nat.add_mod, Nat.mod_mod, ← Nat.add_mod, Nat.mod_eq_of_lt hstep])
          refine Eval.to (.iteTrue ta (.iteTrue tb (.iteTrue te (eval_call hH hh
            (.cons (eval_var_of va) (.cons (eval_var_of vb) (.cons hadd .nil))) (by simp [hhs])
            (by simpa [hhs] using mismatch_body hH hhs hab hak hbk hh hxs hys (i + 1) hstep))))) ?_
          simp only [firstDiff, heq, ↓reduceIte, Value.int.injEq]
          omega
        · rw [show decide (xs[i] = ys[i]) = false by simp [heq]] at te
          exact Eval.to (.iteTrue ta (.iteTrue tb (.iteFalse te here))) (by simp [firstDiff, heq])
      · rw [show decide (i < ys.length) = false by simp [hib]] at tb
        rw [List.drop_eq_nil_of_le (by omega : ys.length ≤ i)]
        exact Eval.to (.iteTrue ta (.iteFalse tb here)) (by cases xs.drop i <;> simp [firstDiff])
    · rw [show decide (i < xs.length) = false by simp [hia]] at ta
      rw [List.drop_eq_nil_of_le (by omega : xs.length ≤ i)]
      exact Eval.to (.iteFalse ta here) (by simp [firstDiff])
termination_by i => xs.length - i

end

/- the shape, read back -/

section shape
variable {sh : SeqShape} (hsh : seqShapeOk P sh = true)
include hsh

theorem shape_parts :
    (∃ T, P.datatypes[sh.d]? = some T ∧ T.ctors.map (·.fields) = [[], [.data sh.d, sh.elem]]) ∧
    optShaped sh.count (fun c => fnShaped P c [.data sh.d] (lenTy sh.w) fun
      | [s] => countBody sh.d sh.w c s
      | _ => .bool false) = true ∧
    optShaped sh.fits (fun f => match sh.count with
      | some c => fnShaped P f [.data sh.d] .bool fun
        | [s] => fitsBody sh.d sh.w c f s
        | _ => .bool false
      | none => false) = true ∧
    optShaped sh.get (fun g => match sh.count with
      | some c => fnShaped P g [.data sh.d, lenTy sh.w] sh.elem fun
        | [s, i] => getBody sh.d sh.w c g sh.elem s i
        | _ => .bool false
      | none => false) = true ∧
    optShaped sh.set (fun f => match sh.count with
      | some c => fnShaped P f [.data sh.d, lenTy sh.w, sh.elem] (.data sh.d) fun
        | [s, i, x] => setBody sh.d sh.w c f sh.elem s i x
        | _ => .bool false
      | none => false) = true ∧
    optShaped sh.take (fun f => match sh.count with
      | some c => fnShaped P f [.data sh.d, lenTy sh.w] (.data sh.d) fun
        | [s, n] => takeBody sh.d sh.w c f s n
        | _ => .bool false
      | none => false) = true ∧
    optShaped sh.drop (fun f => match sh.count with
      | some c => fnShaped P f [.data sh.d, lenTy sh.w] (.data sh.d) fun
        | [s, k] => dropBody sh.d sh.w c f sh.elem s k
        | _ => .bool false
      | none => false) = true ∧
    optShaped sh.cat (fun f => fnShaped P f [.data sh.d, .data sh.d] (.data sh.d) fun
      | [a, b] => catBody sh.d f sh.elem a b
      | _ => .bool false) = true ∧
    optShaped sh.less (fun f => match sh.count with
      | some c =>
        match sh.get, sh.elem with
        | some g, .int ew false => fnShaped P f [.data sh.d, .data sh.d, lenTy sh.w] .bool fun
          | [a, b, i] => lessBody sh.d sh.w c g f ew a b i
          | _ => .bool false
        | _, _ => false
      | none => false) = true ∧
    optShaped sh.mismatch (fun f => match sh.count with
      | some c =>
        match sh.get with
        | some g => fnShaped P f [.data sh.d, .data sh.d, lenTy sh.w] (lenTy sh.w) fun
          | [a, b, i] => mismatchBody sh.d sh.w c g f sh.elem a b i
          | _ => .bool false
        | none => false
      | none => false) = true ∧
    optShaped sh.grow (fun g => match sh.count with
      | some c => fnShaped P g [.data sh.d, sh.elem] (.data sh.d) fun
        | [s, x] => growBody sh.d sh.w c sh.elem s x
        | _ => .bool false
      | none => false) = true := by
  simp only [seqShapeOk, Bool.and_eq_true] at hsh
  obtain ⟨⟨⟨⟨⟨⟨⟨⟨⟨⟨hd, hc⟩, hf⟩, hg⟩, hs⟩, ht⟩, hdr⟩, hca⟩, hle⟩, hmm⟩, hgr⟩ := hsh
  refine ⟨?_, hc, hf, hg, hs, ht, hdr, hca, hle, hmm, hgr⟩
  cases hT : P.datatypes[sh.d]? with
  | none => simp [hT] at hd
  | some T => simp only [hT, beq_iff_eq] at hd; exact ⟨T, rfl, hd⟩

theorem shape_data : ∃ T, P.datatypes[sh.d]? = some T ∧ T.ctors.map (·.fields) = [[], [.data sh.d, sh.elem]] :=
  (shape_parts hsh).1

theorem shape_count {c : Nat} (hc : sh.count = some c) :
    ∃ F p, P.functions[c]? = some F ∧ F.params = [(p, .data sh.d)] ∧ F.body = some (countBody sh.d sh.w c p) := by
  have h := (shape_parts hsh).2.1
  rw [hc] at h
  simp only [optShaped] at h
  obtain ⟨F, b, hF, hs, _, hb, he⟩ := fnShaped_spec h
  obtain ⟨p, hp⟩ := params_one hs
  rw [hp] at he
  simp only [List.map_cons, List.map_nil] at he
  exact ⟨F, p, hF, hp, by rw [hb, he]⟩

theorem shape_fits {c f : Nat} (hc : sh.count = some c) (hf : sh.fits = some f) :
    ∃ G q, P.functions[f]? = some G ∧ G.params = [(q, .data sh.d)] ∧ G.body = some (fitsBody sh.d sh.w c f q) := by
  have h := (shape_parts hsh).2.2.1
  rw [hf] at h
  simp only [optShaped, hc] at h
  obtain ⟨G, b, hG, hs, _, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, hq⟩ := params_one hs
  rw [hq] at he
  simp only [List.map_cons, List.map_nil] at he
  exact ⟨G, q, hG, hq, by rw [hb, he]⟩

theorem shape_get {c g : Nat} (hc : sh.count = some c) (hg : sh.get = some g) :
    ∃ G q r, P.functions[g]? = some G ∧ G.params = [(q, .data sh.d), (r, lenTy sh.w)] ∧ q ≠ r ∧
      G.body = some (getBody sh.d sh.w c g sh.elem q r) := by
  have h := (shape_parts hsh).2.2.2.1
  rw [hg] at h
  simp only [optShaped, hc] at h
  obtain ⟨G, b, hG, hs, hnd, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, r, hq⟩ := params_two hs
  rw [hq] at he hnd
  simp only [List.map_cons, List.map_nil] at he
  simp at hnd
  exact ⟨G, q, r, hG, hq, hnd, by rw [hb, he]⟩

theorem shape_set {c f : Nat} (hc : sh.count = some c) (hf : sh.set = some f) :
    ∃ G q r t, P.functions[f]? = some G ∧ G.params = [(q, .data sh.d), (r, lenTy sh.w), (t, sh.elem)] ∧
      q ≠ r ∧ q ≠ t ∧ r ≠ t ∧ G.body = some (setBody sh.d sh.w c f sh.elem q r t) := by
  have h := (shape_parts hsh).2.2.2.2.1
  rw [hf] at h
  simp only [optShaped, hc] at h
  obtain ⟨G, b, hG, hs, hnd, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, r, t, hq⟩ := params_three hs
  rw [hq] at he hnd
  simp only [List.map_cons, List.map_nil] at he
  simp at hnd
  exact ⟨G, q, r, t, hG, hq, hnd.1.1, hnd.1.2, hnd.2, by rw [hb, he]⟩

theorem shape_take {c f : Nat} (hc : sh.count = some c) (hf : sh.take = some f) :
    ∃ G q r, P.functions[f]? = some G ∧ G.params = [(q, .data sh.d), (r, lenTy sh.w)] ∧ q ≠ r ∧
      G.body = some (takeBody sh.d sh.w c f q r) := by
  have h := (shape_parts hsh).2.2.2.2.2.1
  rw [hf] at h
  simp only [optShaped, hc] at h
  obtain ⟨G, b, hG, hs, hnd, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, r, hq⟩ := params_two hs
  rw [hq] at he hnd
  simp only [List.map_cons, List.map_nil] at he
  simp at hnd
  exact ⟨G, q, r, hG, hq, hnd, by rw [hb, he]⟩

theorem shape_drop {c f : Nat} (hc : sh.count = some c) (hf : sh.drop = some f) :
    ∃ G q r, P.functions[f]? = some G ∧ G.params = [(q, .data sh.d), (r, lenTy sh.w)] ∧ q ≠ r ∧
      G.body = some (dropBody sh.d sh.w c f sh.elem q r) := by
  have h := (shape_parts hsh).2.2.2.2.2.2.1
  rw [hf] at h
  simp only [optShaped, hc] at h
  obtain ⟨G, b, hG, hs, hnd, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, r, hq⟩ := params_two hs
  rw [hq] at he hnd
  simp only [List.map_cons, List.map_nil] at he
  simp at hnd
  exact ⟨G, q, r, hG, hq, hnd, by rw [hb, he]⟩

theorem shape_cat {f : Nat} (hf : sh.cat = some f) :
    ∃ G q r, P.functions[f]? = some G ∧ G.params = [(q, .data sh.d), (r, .data sh.d)] ∧ q ≠ r ∧
      G.body = some (catBody sh.d f sh.elem q r) := by
  have h := (shape_parts hsh).2.2.2.2.2.2.2.1
  rw [hf] at h
  simp only [optShaped] at h
  obtain ⟨G, b, hG, hs, hnd, hb, he⟩ := fnShaped_spec h
  obtain ⟨q, r, hq⟩ := params_two hs
  rw [hq] at he hnd
  simp only [List.map_cons, List.map_nil] at he
  simp at hnd
  exact ⟨G, q, r, hG, hq, hnd, by rw [hb, he]⟩

/- each function in call form -/

variable {ρ : Env} {stk : Stack} {ty : Ty}

theorem ev_count {c : Nat} (hc : sh.count = some c) {t : Term} {xs : List Value}
    (ht : Eval P I ρ stk t (seqVal xs)) : Eval P I ρ stk (.app c ty [t]) (.int (xs.length % 2 ^ sh.w)) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  exact eval_count hF hps hb ht

theorem ev_fits {c f : Nat} (hc : sh.count = some c) (hf : sh.fits = some f) {t : Term} {xs : List Value}
    (ht : Eval P I ρ stk t (seqVal xs)) : Eval P I ρ stk (.app f ty [t]) (.bool (decide (xs.length < 2 ^ sh.w))) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, hG, hqs, hg⟩ := shape_fits hsh hc hf
  exact eval_call hG hg (.cons ht .nil) (by simp [hqs]) (by simpa [hqs] using fits_body hF hps hb hG hqs hg xs)

theorem ev_get {c g : Nat} (hc : sh.count = some c) (hg : sh.get = some g) {t u : Term} {xs : List Value}
    {i : Nat} {v : Value} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int i))
    (hlen : xs.length < 2 ^ sh.w) (hv : xs[i]? = some v) : Eval P I ρ stk (.app g ty [t, u]) v := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_get hsh hc hg
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using get_value hF hps hb hG hqs hne hgb xs hlen i v hv)

theorem ev_get_defined {c g : Nat} (hc : sh.count = some c) (hg : sh.get = some g) {t u : Term}
    {xs : List Value} {i : Nat} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int i))
    (hi : i < 2 ^ sh.w) (hlt : i < xs.length) : ∃ v, Eval P I ρ stk (.app g ty [t, u]) v := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_get hsh hc hg
  obtain ⟨v, hv⟩ := get_defined hF hps hb hG hqs hne hgb xs i hi hlt
  exact ⟨v, eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs]) (by simpa [hqs] using hv)⟩

theorem ev_set_defined {c f : Nat} (hc : sh.count = some c) (hf : sh.set = some f) {t u z : Term}
    {xs : List Value} {i : Nat} {y : Value} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int i))
    (hz : Eval P I ρ stk z y) (hi : i < 2 ^ sh.w) (hlt : i < xs.length) :
    ∃ v, Eval P I ρ stk (.app f ty [t, u, z]) v := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, s', hG, hqs, hqr, hqt, hrt, hgb⟩ := shape_set hsh hc hf
  obtain ⟨v, hv⟩ := set_defined hF hps hb hG hqs hqr hqt hrt hgb xs i y hi hlt
  exact ⟨v, eval_call hG hgb (.cons ht (.cons hu (.cons hz .nil))) (by simp [hqs]) (by simpa [hqs] using hv)⟩

theorem ev_take {c f : Nat} (hc : sh.count = some c) (hf : sh.take = some f) {t u : Term} {xs : List Value}
    {n : Nat} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int n))
    (hlen : xs.length < 2 ^ sh.w) (hn : n < 2 ^ sh.w) : Eval P I ρ stk (.app f ty [t, u]) (seqVal (xs.take n)) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_take hsh hc hf
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using take_value hF hps hb hG hqs hne hgb xs hlen n hn)

theorem ev_drop {c f : Nat} (hc : sh.count = some c) (hf : sh.drop = some f) {t u : Term} {xs : List Value}
    {k : Nat} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int k))
    (hlen : xs.length < 2 ^ sh.w) (hk : k < 2 ^ sh.w) : Eval P I ρ stk (.app f ty [t, u]) (seqVal (xs.drop k)) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_drop hsh hc hf
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using drop_value hF hps hb hG hqs hne hgb xs hlen k hk)

theorem ev_drop_zero {c f : Nat} (hc : sh.count = some c) (hf : sh.drop = some f) {t u : Term} {xs : List Value}
    (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int 0)) :
    Eval P I ρ stk (.app f ty [t, u]) (seqVal xs) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_drop hsh hc hf
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using drop_zero hF hps hb hG hqs hne hgb xs)

theorem ev_cat {f : Nat} (hf : sh.cat = some f) {t u : Term} {xs ys : List Value}
    (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (seqVal ys)) :
    Eval P I ρ stk (.app f ty [t, u]) (seqVal (xs ++ ys)) := by
  obtain ⟨G, q, r, hG, hqs, hne, hgb⟩ := shape_cat hsh hf
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using cat_value hG hqs hne hgb xs ys)

theorem shape_less {f : Nat} (hf : sh.less = some f) :
    ∃ c g ew H a b k, sh.count = some c ∧ sh.get = some g ∧ sh.elem = .int ew false ∧ P.functions[f]? = some H ∧
      H.params = [(a, .data sh.d), (b, .data sh.d), (k, lenTy sh.w)] ∧ a ≠ b ∧ a ≠ k ∧ b ≠ k ∧
      H.body = some (lessBody sh.d sh.w c g f ew a b k) := by
  have h := (shape_parts hsh).2.2.2.2.2.2.2.2.1
  rw [hf] at h
  simp only [optShaped] at h
  cases hc : sh.count with
  | none => simp [hc] at h
  | some c =>
    cases hg : sh.get with
    | none => simp [hc, hg] at h
    | some g =>
      cases he : sh.elem with
      | int ew sg =>
        cases sg with
        | true => simp [hc, hg, he] at h
        | false =>
          simp only [hc, hg, he] at h
          obtain ⟨H, bd, hH, hs, hnd, hb, hbe⟩ := fnShaped_spec h
          obtain ⟨a, b, k, hk⟩ := params_three hs
          rw [hk] at hbe hnd
          simp only [List.map_cons, List.map_nil] at hbe
          simp at hnd
          exact ⟨c, g, ew, H, a, b, k, rfl, rfl, rfl, hH, hk, hnd.1.1, hnd.1.2, hnd.2, by rw [hb, hbe]⟩
      | bool => simp [hc, hg, he] at h
      | data _ => simp [hc, hg, he] at h

theorem ev_less {f : Nat} (hf : sh.less = some f) {ew : Nat} (he : sh.elem = .int ew false) {ta tb ti : Term}
    {ns ms : List Nat} {i : Nat} (ha : Eval P I ρ stk ta (seqVal (ns.map .int)))
    (hb : Eval P I ρ stk tb (seqVal (ms.map .int))) (hi : Eval P I ρ stk ti (.int i))
    (hns : ns.length < 2 ^ sh.w) (hms : ms.length < 2 ^ sh.w) (hiw : i < 2 ^ sh.w)
    (hne : ∀ x ∈ ns, x < 2 ^ ew) (hme : ∀ y ∈ ms, y < 2 ^ ew) :
    Eval P I ρ stk (.app f ty [ta, tb, ti]) (.bool (lexLt (ns.drop i) (ms.drop i))) := by
  obtain ⟨c, g, ew', H, a, b, k, hc, hg, he', hH, hhs, hab, hak, hbk, hh⟩ := shape_less hsh hf
  rw [he] at he'
  cases he'
  obtain ⟨F, p, hF, hps, hfb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hqr, hgb⟩ := shape_get hsh hc hg
  rw [he] at hgb
  exact eval_call hH hh (.cons ha (.cons hb (.cons hi .nil))) (by simp [hhs])
    (by simpa [hhs] using less_body hF hps hfb hG hqs hqr hgb hH hhs hab hak hbk hh hns hms hne hme i hiw)

theorem shape_mismatch {f : Nat} (hf : sh.mismatch = some f) :
    ∃ c g H a b k, sh.count = some c ∧ sh.get = some g ∧ P.functions[f]? = some H ∧
      H.params = [(a, .data sh.d), (b, .data sh.d), (k, lenTy sh.w)] ∧ a ≠ b ∧ a ≠ k ∧ b ≠ k ∧
      H.body = some (mismatchBody sh.d sh.w c g f sh.elem a b k) := by
  have h := (shape_parts hsh).2.2.2.2.2.2.2.2.2.1
  rw [hf] at h
  simp only [optShaped] at h
  cases hc : sh.count with
  | none => simp [hc] at h
  | some c =>
    cases hg : sh.get with
    | none => simp [hc, hg] at h
    | some g =>
      simp only [hc, hg] at h
      obtain ⟨H, bd, hH, hs, hnd, hb, hbe⟩ := fnShaped_spec h
      obtain ⟨a, b, k, hk⟩ := params_three hs
      rw [hk] at hbe hnd
      simp only [List.map_cons, List.map_nil] at hbe
      simp at hnd
      exact ⟨c, g, H, a, b, k, rfl, rfl, hH, hk, hnd.1.1, hnd.1.2, hnd.2, by rw [hb, hbe]⟩

theorem ev_mismatch {f : Nat} (hf : sh.mismatch = some f) {ta tb ti : Term} {xs ys : List Value} {i : Nat}
    (ha : Eval P I ρ stk ta (seqVal xs)) (hb : Eval P I ρ stk tb (seqVal ys)) (hi : Eval P I ρ stk ti (.int i))
    (hxs : xs.length < 2 ^ sh.w) (hys : ys.length < 2 ^ sh.w) (hiw : i < 2 ^ sh.w) :
    Eval P I ρ stk (.app f ty [ta, tb, ti]) (.int (i + firstDiff (xs.drop i) (ys.drop i))) := by
  obtain ⟨c, g, H, a, b, k, hc, hg, hH, hhs, hab, hak, hbk, hh⟩ := shape_mismatch hsh hf
  obtain ⟨F, p, hF, hps, hfb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, hG, hqs, hqr, hgb⟩ := shape_get hsh hc hg
  exact eval_call hH hh (.cons ha (.cons hb (.cons hi .nil))) (by simp [hhs])
    (by simpa [hhs] using mismatch_body hF hps hfb hG hqs hqr hgb hH hhs hab hak hbk hh hxs hys i hiw)

theorem ev_set {c f : Nat} (hc : sh.count = some c) (hf : sh.set = some f) {t u z : Term} {xs : List Value}
    {i : Nat} {y : Value} (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u (.int i))
    (hz : Eval P I ρ stk z y) (hlen : xs.length < 2 ^ sh.w) (hlt : i < xs.length) :
    Eval P I ρ stk (.app f ty [t, u, z]) (seqVal (xs.set i y)) := by
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  obtain ⟨G, q, r, s', hG, hqs, hqr, hqt, hrt, hgb⟩ := shape_set hsh hc hf
  exact eval_call hG hgb (.cons ht (.cons hu (.cons hz .nil))) (by simp [hqs])
    (by simpa [hqs] using set_value hF hps hb hG hqs hqr hqt hrt hgb xs hlen i y hlt)

theorem shape_grow {g : Nat} (hg : sh.grow = some g) :
    ∃ c G q r, sh.count = some c ∧ P.functions[g]? = some G ∧ G.params = [(q, .data sh.d), (r, sh.elem)] ∧ q ≠ r ∧
      G.body = some (growBody sh.d sh.w c sh.elem q r) := by
  have h := (shape_parts hsh).2.2.2.2.2.2.2.2.2.2
  rw [hg] at h
  simp only [optShaped] at h
  cases hc : sh.count with
  | none => simp [hc] at h
  | some c =>
    simp only [hc] at h
    obtain ⟨G, bd, hG, hs, hnd, hb, hbe⟩ := fnShaped_spec h
    obtain ⟨q, r, hq⟩ := params_two hs
    rw [hq] at hbe hnd
    simp only [List.map_cons, List.map_nil] at hbe
    simp at hnd
    exact ⟨c, G, q, r, rfl, hG, hq, hnd, by rw [hb, hbe]⟩

theorem ev_grow {g : Nat} (hg : sh.grow = some g) {t u : Term} {xs : List Value} {v : Value}
    (ht : Eval P I ρ stk t (seqVal xs)) (hu : Eval P I ρ stk u v) :
    Eval P I ρ stk (.app g ty [t, u]) (seqVal (if xs.length % 2 ^ sh.w < 2 ^ sh.w - 1 then xs ++ [v] else xs)) := by
  obtain ⟨c, G, q, r, hc, hG, hqs, hne, hgb⟩ := shape_grow hsh hg
  obtain ⟨F, p, hF, hps, hb⟩ := shape_count hsh hc
  exact eval_call hG hgb (.cons ht (.cons hu .nil)) (by simp [hqs])
    (by simpa [hqs] using grow_value hF hps hb hne xs v)

end shape

/- premises and claims -/

section facts
variable {ρ : Env}

theorem seq_var {sh : SeqShape} (hsh : seqShapeOk P sh = true) {vars : List (Nat × Ty)}
    (hρ : Env.wellSorted P ρ vars) {x : Nat} (hx : (x, .data sh.d) ∈ vars) :
    ∃ xs, Eval P I ρ [] (.var x (.data sh.d)) (seqVal xs) := by
  obtain ⟨T, hT, hct⟩ := shape_data hsh
  obtain ⟨xs, h⟩ := seqVal_of_hasTy hT hct (hρ _ hx)
  exact ⟨xs, eval_var_of h⟩

theorem len_var {vars : List (Nat × Ty)} (hρ : Env.wellSorted P ρ vars) {x w : Nat} (hx : (x, lenTy w) ∈ vars) :
    ∃ n, Eval P I ρ [] (.var x (lenTy w)) (.int n) ∧ n < 2 ^ w := by
  obtain ⟨n, h, hn⟩ := int_of_hasTy' (hρ _ hx)
  exact ⟨n, eval_var_of h, hn⟩

theorem any_var {x : Nat} {ty : Ty} : Eval P I ρ [] (.var x ty) (ρ x) := .var

theorem prem_le {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (hx : x < 2 ^ w) (hy : y < 2 ^ w) (h : Truth P I ρ (.bin .le .bool (lenTy w) a b)) : x ≤ y := by
  have := Eval.det (Eval.bin (v := .bool (Bits.le false w x y)) ha hb (by simp [applyBin, lenTy, Ty.width, Ty.signed])) h
  simp only [Value.bool.injEq, bits_le_eq hx hy, decide_eq_true_eq] at this
  exact this

theorem prem_lt {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (hx : x < 2 ^ w) (hy : y < 2 ^ w) (h : Truth P I ρ (.bin .lt .bool (lenTy w) a b)) : x < y := by
  have := Eval.det (Eval.bin (v := .bool (Bits.lt false w x y)) ha hb (by simp [applyBin, lenTy, Ty.width, Ty.signed])) h
  simp only [Value.bool.injEq, bits_lt_eq hx hy, decide_eq_true_eq] at this
  exact this

theorem prem_eq {ty : Ty} {x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (h : Truth P I ρ (.bin .eq .bool ty a b)) : x = y := by
  have := Eval.det (Eval.bin (v := .bool (x == y)) ha hb (by simp [applyBin])) h
  simpa using this

theorem prem_true {t : Term} {b : Bool} (ht : Eval P I ρ [] t (.bool b)) (h : Truth P I ρ t) : b = true := by
  have := Eval.det ht h
  simpa using this

theorem claim_eq_int {ty : Ty} {x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (e : x = y) : Truth P I ρ (.bin .eq .bool ty a b) :=
  .bin ha hb (by simp [applyBin, e])

theorem claim_same {ty : Ty} {v : Value} {a b : Term} (ha : Eval P I ρ [] a v) (hb : Eval P I ρ [] b v) :
    Truth P I ρ (.bin .eq .bool ty a b) := by
  refine .bin ha hb ?_
  cases v <;> simp [applyBin]

theorem ev_add {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y)) :
    Eval P I ρ [] (.bin .add (lenTy w) (lenTy w) a b) (.int ((x + y) % 2 ^ w)) :=
  .bin ha hb (by simp [applyBin, lenTy, Ty.width, bits_add_eq])

theorem ev_sub {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (hx : x < 2 ^ w) (hyx : y ≤ x) : Eval P I ρ [] (.bin .sub (lenTy w) (lenTy w) a b) (.int (x - y)) :=
  .bin ha hb (by simp [applyBin, lenTy, Ty.width, bits_sub_eq hx hyx])

theorem ev_top {w : Nat} : Eval P I ρ [] (.int (lenTy w) (2 ^ w - 1)) (.int (2 ^ w - 1)) := by
  have : (2 ^ w - 1) % 2 ^ w = 2 ^ w - 1 := Nat.mod_eq_of_lt (by have := Nat.two_pow_pos w; omega)
  have h := (eval_lenLit (P := P) (I := I) (ρ := ρ) (stk := []) (w := w) (n := 2 ^ w - 1))
  rwa [this] at h

theorem ev_zero {w : Nat} : Eval P I ρ [] (.int (lenTy w) 0) (.int 0) := by
  have h := (eval_lenLit (P := P) (I := I) (ρ := ρ) (stk := []) (w := w) (n := 0))
  simpa using h

theorem mod_small {x w : Nat} (h : x < 2 ^ w) : x % 2 ^ w = x := Nat.mod_eq_of_lt h

theorem lt_pow {w : Nat} (x : Nat) : x % 2 ^ w < 2 ^ w := Nat.mod_lt _ (Nat.two_pow_pos w)

theorem mem0 {α : Type} {a : α} {l : List α} : a ∈ a :: l := List.mem_cons_self
theorem mem1 {α : Type} {a b : α} {l : List α} : b ∈ a :: b :: l := List.mem_cons_of_mem _ List.mem_cons_self
theorem mem2 {α : Type} {a b c : α} {l : List α} : c ∈ a :: b :: c :: l := List.mem_cons_of_mem _ mem1

-- the values a claim compares, read off directly
theorem ev_not {t : Term} {b : Bool} (ht : Eval P I ρ [] t (.bool b)) : Eval P I ρ [] (SeqShape.notT t) (.bool !b) :=
  .un ht (by simp [applyUn])

theorem ev_eqv {ty : Ty} {a b : Term} {v u : Value} (ha : Eval P I ρ [] a v) (hb : Eval P I ρ [] b u) :
    Eval P I ρ [] (.bin .eq .bool ty a b) (.bool (decide (v = u))) :=
  .bin ha hb (applyBin_eq_val _ _ _ _)

theorem ev_lt {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (hx : x < 2 ^ w) (hy : y < 2 ^ w) : Eval P I ρ [] (.bin .lt .bool (lenTy w) a b) (.bool (decide (x < y))) :=
  .bin ha hb (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_lt_eq hx hy])

theorem ev_le {w x y : Nat} {a b : Term} (ha : Eval P I ρ [] a (.int x)) (hb : Eval P I ρ [] b (.int y))
    (hx : x < 2 ^ w) (hy : y < 2 ^ w) : Eval P I ρ [] (.bin .le .bool (lenTy w) a b) (.bool (decide (x ≤ y))) :=
  .bin ha hb (by simp [applyBin, lenTy, Ty.width, Ty.signed, bits_le_eq hx hy])

theorem map_int_inj : ∀ {ns ms : List Nat}, ns.map Value.int = ms.map Value.int → ns = ms
  | [], [], _ => rfl
  | [], _ :: _, h => by simp at h
  | _ :: _, [], h => by simp at h
  | _ :: _, _ :: _, h => by
    simp only [List.map_cons, List.cons.injEq, Value.int.injEq] at h
    rw [h.1, map_int_inj h.2]

theorem seqVal_ints_inj {ns ms : List Nat} (h : seqVal (ns.map Value.int) = seqVal (ms.map Value.int)) : ns = ms :=
  map_int_inj (seqVal_inj h)

end facts

/- the facts -/

section theory
variable {sh : SeqShape} (hsh : seqShapeOk P sh = true)
include hsh
open SeqShape

theorem fits_of {c fi : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) {ρ : Env} {t : Term}
    {xs : List Value} (hs : Eval P I ρ [] t (seqVal xs)) (h : Truth P I ρ (fitsOf fi t)) : xs.length < 2 ^ sh.w := by
  simpa using prem_true (ev_fits (ty := .bool) hsh hc hfi hs) h

theorem fits_val {c fi : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) {ρ : Env} {t : Term}
    {xs : List Value} (hs : Eval P I ρ [] t (seqVal xs)) (h : xs.length < 2 ^ sh.w) : Truth P I ρ (fitsOf fi t) := by
  have := ev_fits (ty := .bool) hsh hc hfi hs
  rwa [show decide (xs.length < 2 ^ sh.w) = true by simp [h]] at this

theorem count_small {c : Nat} (hc : sh.count = some c) {ρ : Env} {t : Term} {xs : List Value}
    (hs : Eval P I ρ [] t (seqVal xs)) (h : xs.length < 2 ^ sh.w) :
    Eval P I ρ [] (.app c (lenTy sh.w) [t]) (.int xs.length) := by
  have := ev_count (ty := lenTy sh.w) hsh hc hs
  rwa [mod_small h] at this

theorem fact0 {c g : Nat} (hc : sh.count = some c) (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (definedness sh.elem (sh.getOf g (sh.sv 0) (sh.nv 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hi, hn⟩ := len_var hρ mem1
  have hlt := prem_lt hi (ev_count hsh hc hs) hn (lt_pow _) (hp _ mem0)
  obtain ⟨v, hv⟩ := ev_get_defined (ty := sh.elem) hsh hc hg hs hi hn (Nat.lt_of_lt_of_le hlt (Nat.mod_le _ _))
  exact claim_same hv hv

theorem fact1 {c f : Nat} (hc : sh.count = some c) (hf : sh.set = some f) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)] [sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (definedness (.data sh.d) (sh.setOf f (sh.sv 0) (sh.nv 1) (sh.ev 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hi, hn⟩ := len_var hρ mem1
  have hlt := prem_lt hi (ev_count hsh hc hs) hn (lt_pow _) (hp _ mem0)
  obtain ⟨v, hv⟩ := ev_set_defined (ty := .data sh.d) hsh hc hf hs hi any_var hn
    (Nat.lt_of_lt_of_le hlt (Nat.mod_le _ _))
  exact claim_same hv hv

theorem fact2 {c fi dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqN (sh.countOf c (sh.dropOf dr (sh.sv 0) (sh.nv 1))) (sh.sub (sh.countOf c (sh.sv 0)) (sh.nv 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hcnt := count_small hsh hc hs hfit
  have hle := prem_le hk hcnt hkw hfit (hp _ mem1)
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw
  exact claim_eq_int (ev_count hsh hc hd) (ev_sub hcnt hk hfit hle)
    (by rw [List.length_drop, mod_small (by omega)])

theorem fact3 {c dr : Nat} (hc : sh.count = some c) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [sh.eqN (sh.nv 1) (.int (lenTy sh.w) 0)]
      (sh.eqS (sh.dropOf dr (sh.sv 0) (sh.nv 1)) (sh.sv 0))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  have h0 := prem_eq hk ev_zero (hp _ mem0)
  subst h0
  exact claim_same (ev_drop_zero (ty := .data sh.d) hsh hc hdr hs hk) hs

theorem fact4 {c fi dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.eqN (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.dropOf dr (sh.sv 0) (sh.nv 1)) sh.empty)).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have he := prem_eq hk (count_small hsh hc hs hfit) (hp _ mem1)
  subst he
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw
  rw [List.drop_eq_nil_of_le (Nat.le_refl _)] at hd
  exact claim_same hd (.ctor .nil)

theorem fact5 {c fi dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0)]
      (fitsOf fi (sh.dropOf dr (sh.sv 0) (sh.nv 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  exact fits_val hsh hc hfi (ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw) (by simp; omega)

theorem fact6 {c fi dr g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0)),
        sh.lt (sh.nv 2) (sh.sub (sh.countOf c (sh.sv 0)) (sh.nv 1))]
      (sh.eqE (sh.getOf g (sh.dropOf dr (sh.sv 0) (sh.nv 1)) (sh.nv 2))
        (sh.getOf g (sh.sv 0) (sh.add (sh.nv 1) (sh.nv 2))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  obtain ⟨j, hj, hjw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hcnt := count_small hsh hc hs hfit
  have hle := prem_le hk hcnt hkw hfit (hp _ mem1)
  have hlt := prem_lt hj (ev_sub hcnt hk hfit hle) hjw (by omega) (hp _ mem2)
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw
  have hv : xs[k + j]? = some (xs[k + j]'(by omega)) := List.getElem?_eq_getElem (by omega)
  have hv' : (xs.drop k)[j]? = some (xs[k + j]'(by omega)) := by rw [List.getElem?_drop]; exact hv
  have hsum := ev_add (w := sh.w) hk hj
  rw [mod_small (by omega : k + j < 2 ^ sh.w)] at hsum
  exact claim_same (ev_get hsh hc hg hd hj (by simp; omega) hv') (ev_get hsh hc hg hs hsum hfit hv)

theorem fact7 {c fi dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0)),
        sh.le (sh.nv 2) (sh.sub (sh.countOf c (sh.sv 0)) (sh.nv 1))]
      (sh.eqS (sh.dropOf dr (sh.dropOf dr (sh.sv 0) (sh.nv 1)) (sh.nv 2))
        (sh.dropOf dr (sh.sv 0) (sh.add (sh.nv 1) (sh.nv 2))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem1
  obtain ⟨g, hg, hgw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hcnt := count_small hsh hc hs hfit
  have hle := prem_le hk hcnt hkw hfit (hp _ mem1)
  have hle2 := prem_le hg (ev_sub hcnt hk hfit hle) hgw (by omega) (hp _ mem2)
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw
  have hd2 := ev_drop (ty := .data sh.d) hsh hc hdr hd hg (by simp; omega) hgw
  have hsum := ev_add (w := sh.w) hk hg
  rw [mod_small (by omega : k + g < 2 ^ sh.w)] at hsum
  have hd3 := ev_drop (ty := .data sh.d) hsh hc hdr hs hsum hfit (by omega)
  rw [List.drop_drop] at hd2
  rw [Nat.add_comm] at hd3
  exact claim_same hd2 (by rwa [Nat.add_comm] at hd3)

theorem fact8 {c fi tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqN (sh.countOf c (sh.takeOf tk (sh.sv 0) (sh.nv 1))) (sh.nv 1))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hle := prem_le hn (count_small hsh hc hs hfit) hnw hfit (hp _ mem1)
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  exact claim_eq_int (ev_count hsh hc ht) hn (by rw [List.length_take, Nat.min_eq_left hle, mod_small hnw])

theorem fact9 {c fi tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.eqN (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.takeOf tk (sh.sv 0) (sh.nv 1)) (sh.sv 0))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have he := prem_eq hn (count_small hsh hc hs hfit) (hp _ mem1)
  subst he
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  rw [List.take_of_length_le (Nat.le_refl _)] at ht
  exact claim_same ht hs

theorem fact10 {c fi tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0)]
      (fitsOf fi (sh.takeOf tk (sh.sv 0) (sh.nv 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  exact fits_val hsh hc hfi (ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw)
    (by simp; omega)

theorem fact11 {c fi tk g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0)), sh.lt (sh.nv 2) (sh.nv 1)]
      (sh.eqE (sh.getOf g (sh.takeOf tk (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.getOf g (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  obtain ⟨j, hj, hjw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hle := prem_le hn (count_small hsh hc hs hfit) hnw hfit (hp _ mem1)
  have hlt := prem_lt hj hn hjw hnw (hp _ mem2)
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have hv : xs[j]? = some (xs[j]'(by omega)) := List.getElem?_eq_getElem (by omega)
  have hv' : (xs.take n)[j]? = some (xs[j]'(by omega)) := by rw [List.getElem?_take_of_lt hlt]; exact hv
  exact claim_same (ev_get hsh hc hg ht hj (by simp; omega) hv')
    (ev_get hsh hc hg hs hj hfit hv)

theorem fact12 {c fi tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.le (sh.nv 2) (sh.nv 1), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.takeOf tk (sh.takeOf tk (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.takeOf tk (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  obtain ⟨m, hm, hmw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hmn := prem_le hm hn hmw hnw (hp _ mem1)
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have ht2 := ev_take (ty := .data sh.d) hsh hc htk ht hm (by simp; omega) hmw
  rw [List.take_take, Nat.min_eq_left hmn] at ht2
  exact claim_same ht2 (ev_take hsh hc htk hs hm hfit hmw)

theorem fact13 {c fi tk dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.le (sh.nv 2) (sh.nv 1), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.dropOf dr (sh.takeOf tk (sh.sv 0) (sh.nv 1)) (sh.nv 2))
        (sh.takeOf tk (sh.dropOf dr (sh.sv 0) (sh.nv 2)) (sh.sub (sh.nv 1) (sh.nv 2))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  obtain ⟨g, hg, hgw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hgn := prem_le hg hn hgw hnw (hp _ mem1)
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have hl := ev_drop (ty := .data sh.d) hsh hc hdr ht hg (by simp; omega) hgw
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr hs hg hfit hgw
  have hr := ev_take (ty := .data sh.d) hsh hc htk hd (ev_sub hn hg hnw hgn)
    (by simp; omega) (by omega)
  rw [List.drop_take] at hl
  exact claim_same hl hr

theorem fact14 {c ct : Nat} (hc : sh.count = some c) (hct : sh.cat = some ct) :
    (law [(0, .data sh.d), (1, .data sh.d)] []
      (sh.eqN (sh.countOf c (sh.catOf ct (sh.sv 0) (sh.sv 1)))
        (sh.add (sh.countOf c (sh.sv 0)) (sh.countOf c (sh.sv 1))))).Holds P I := by
  intro ρ hρ _
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  exact claim_eq_int (ev_count hsh hc (ev_cat (ty := .data sh.d) hsh hct ha hb))
    (ev_add (ev_count hsh hc ha) (ev_count hsh hc hb)) (by rw [List.length_append, ← Nat.add_mod])

-- what `joinable` says: both fit, and so does the two together
theorem joinable_of {c fi : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) {ρ : Env}
    (hp : ∀ p ∈ sh.joinable c fi, Truth P I ρ p) {xs ys : List Value}
    (ha : Eval P I ρ [] (sh.sv 0) (seqVal xs)) (hb : Eval P I ρ [] (sh.sv 1) (seqVal ys)) :
    xs.length < 2 ^ sh.w ∧ ys.length < 2 ^ sh.w ∧ xs.length + ys.length < 2 ^ sh.w := by
  have hfa := fits_of hsh hc hfi ha (hp _ mem0)
  have hfb := fits_of hsh hc hfi hb (hp _ mem1)
  have hroom := prem_le (count_small hsh hc hb hfb)
    (ev_sub ev_top (count_small hsh hc ha hfa) (by omega) (by omega)) hfb (by omega)
    (hp _ mem2)
  exact ⟨hfa, hfb, by omega⟩

theorem fact15 {c fi ct : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct) :
    (law [(0, .data sh.d), (1, .data sh.d)] (sh.joinable c fi)
      (fitsOf fi (sh.catOf ct (sh.sv 0) (sh.sv 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨_, _, hsum⟩ := joinable_of hsh hc hfi hp ha hb
  exact fits_val hsh hc hfi (ev_cat (ty := .data sh.d) hsh hct ha hb) (by simpa using hsum)

theorem fact16 {c fi ct tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.eqN (sh.nv 2) (sh.countOf c (sh.sv 0))])
      (sh.eqS (sh.takeOf tk (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.sv 0))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨k, hk, _⟩ := len_var hρ mem2
  obtain ⟨hfa, _, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have he := prem_eq hk (count_small hsh hc ha hfa) (hp _ (List.mem_append_right _ mem0))
  subst he
  have ht := ev_take (ty := .data sh.d) hsh hc htk (ev_cat (ty := .data sh.d) hsh hct ha hb)
    hk (by simpa using hsum) hfa
  rw [List.take_left'] at ht
  · exact claim_same ht ha
  · rfl

theorem fact17 {c fi ct dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.eqN (sh.nv 2) (sh.countOf c (sh.sv 0))])
      (sh.eqS (sh.dropOf dr (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.sv 1))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨k, hk, _⟩ := len_var hρ mem2
  obtain ⟨hfa, _, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have he := prem_eq hk (count_small hsh hc ha hfa) (hp _ (List.mem_append_right _ mem0))
  subst he
  have hd := ev_drop (ty := .data sh.d) hsh hc hdr (ev_cat (ty := .data sh.d) hsh hct ha hb)
    hk (by simpa using hsum) hfa
  rw [List.drop_left'] at hd
  · exact claim_same hd hb
  · rfl

theorem fact18 {c fi ct g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.lt (sh.nv 2) (sh.countOf c (sh.sv 0))])
      (sh.eqE (sh.getOf g (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.getOf g (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨j, hj, hjw⟩ := len_var hρ mem2
  obtain ⟨hfa, _, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have hlt := prem_lt hj (count_small hsh hc ha hfa) hjw hfa (hp _ (List.mem_append_right _ mem0))
  have hv : xs[j]? = some (xs[j]'hlt) := List.getElem?_eq_getElem hlt
  have hv' : (xs ++ ys)[j]? = some (xs[j]'hlt) := by rw [List.getElem?_append_left hlt]; exact hv
  exact claim_same (ev_get hsh hc hg (ev_cat (ty := .data sh.d) hsh hct ha hb) hj (by simpa using hsum) hv')
    (ev_get hsh hc hg ha hj hfa hv)

theorem fact19 {c fi ct g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.le (sh.countOf c (sh.sv 0)) (sh.nv 2),
        sh.lt (sh.nv 2) (sh.add (sh.countOf c (sh.sv 0)) (sh.countOf c (sh.sv 1)))])
      (sh.eqE (sh.getOf g (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2))
        (sh.getOf g (sh.sv 1) (sh.sub (sh.nv 2) (sh.countOf c (sh.sv 0)))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem2
  obtain ⟨hfa, hfb, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have hca := count_small hsh hc ha hfa
  have hle := prem_le hca hk hfa hkw (hp _ (List.mem_append_right _ mem0))
  have hadd := ev_add (w := sh.w) hca (count_small hsh hc hb hfb)
  rw [mod_small hsum] at hadd
  have hlt := prem_lt hk hadd hkw hsum (hp _ (List.mem_append_right _ mem1))
  have hi : k - xs.length < ys.length := by omega
  have hv : ys[k - xs.length]? = some (ys[k - xs.length]'hi) := List.getElem?_eq_getElem hi
  have hv' : (xs ++ ys)[k]? = some (ys[k - xs.length]'hi) := by rw [List.getElem?_append_right hle]; exact hv
  exact claim_same (ev_get hsh hc hg (ev_cat (ty := .data sh.d) hsh hct ha hb) hk (by simpa using hsum) hv')
    (ev_get hsh hc hg hb (ev_sub hk hca hkw hle) hfb hv)

theorem int_seq_var {ρ : Env} {vars : List (Nat × Ty)} (hρ : Env.wellSorted P ρ vars) {x : Nat}
    (hx : (x, .data sh.d) ∈ vars) {ew : Nat} (he : sh.elem = .int ew false) :
    ∃ ns : List Nat, Eval P I ρ [] (.var x (.data sh.d)) (seqVal (ns.map .int)) ∧ ∀ n ∈ ns, n < 2 ^ ew := by
  obtain ⟨T, hT, hct⟩ := shape_data hsh
  obtain ⟨xs, h, hxs⟩ := seqVal_of_hasTy_le hT hct _ _ (Nat.le_refl _) (hρ _ hx)
  rw [he] at hxs
  obtain ⟨ns, rfl, hns⟩ := ints_of_hasTy xs hxs
  exact ⟨ns, eval_var_of h, hns⟩

theorem prem_not {ρ : Env} {t : Term} {b : Bool} (ht : Eval P I ρ [] t (.bool b)) (h : Truth P I ρ (notT t)) :
    b = false := by
  have := Eval.det (Eval.un (v := .bool !b) ht (by simp [applyUn])) h
  simpa using this

theorem claim_not {ρ : Env} {t : Term} (ht : Eval P I ρ [] t (.bool false)) : Truth P I ρ (notT t) :=
  .un ht (by simp [applyUn])

-- the three sequences of an order fact, each its elements' patterns and each fitting
theorem order_parts {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    ∃ c ew, sh.count = some c ∧ sh.elem = .int ew false := by
  obtain ⟨c, _, ew, _, _, _, _, hc, _, he, _⟩ := shape_less hsh hle
  exact ⟨c, ew, hc, he⟩

theorem fact20 {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)] [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1)]
      (definedness .bool (.app le .bool [sh.sv 0, sh.sv 1, sh.nv 2]))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, ew, hc, he⟩ := order_parts hsh hfi hle
  obtain ⟨ns, ha, hne⟩ := int_seq_var hsh hρ mem0 he
  obtain ⟨ms, hb, hme⟩ := int_seq_var hsh hρ mem1 he
  obtain ⟨i, hi, hiw⟩ := len_var hρ mem2
  have hfa := fits_of hsh hc hfi ha (hp _ mem0)
  have hfb := fits_of hsh hc hfi hb (hp _ mem1)
  have h := ev_less (ty := .bool) hsh hle he ha hb hi (by simpa using hfa) (by simpa using hfb) hiw hne hme
  exact claim_same h h

theorem fact21 {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    (law [(0, .data sh.d)] [fitsOf fi (sh.sv 0)] (notT (sh.lessOf le (sh.sv 0) (sh.sv 0)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, ew, hc, he⟩ := order_parts hsh hfi hle
  obtain ⟨ns, ha, hne⟩ := int_seq_var hsh hρ mem0 he
  have hfa := fits_of hsh hc hfi ha (hp _ mem0)
  have h := ev_less (ty := .bool) hsh hle he ha ha (ev_zero (w := sh.w)) (by simpa using hfa) (by simpa using hfa)
    (Nat.two_pow_pos _) hne hne
  rw [List.drop_zero, lexLt_irrefl] at h
  exact claim_not hsh h

theorem fact22 {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, .data sh.d)]
      [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1), fitsOf fi (sh.sv 2),
        sh.lessOf le (sh.sv 0) (sh.sv 1), sh.lessOf le (sh.sv 1) (sh.sv 2)]
      (sh.lessOf le (sh.sv 0) (sh.sv 2))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, ew, hc, he⟩ := order_parts hsh hfi hle
  obtain ⟨ns, ha, hne⟩ := int_seq_var hsh hρ mem0 he
  obtain ⟨ms, hb, hme⟩ := int_seq_var hsh hρ mem1 he
  obtain ⟨ks, hk, hke⟩ := int_seq_var hsh hρ mem2 he
  have hfa : ns.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi ha (hp _ mem0)
  have hfb : ms.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi hb (hp _ mem1)
  have hfk : ks.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi hk (hp _ mem2)
  have hab := prem_true (ev_less (ty := .bool) hsh hle he ha hb (ev_zero (w := sh.w)) hfa hfb (Nat.two_pow_pos _) hne hme)
    (hp _ (List.mem_cons_of_mem _ mem2))
  have hbk := prem_true (ev_less (ty := .bool) hsh hle he hb hk (ev_zero (w := sh.w)) hfb hfk (Nat.two_pow_pos _) hme hke)
    (hp _ (List.mem_cons_of_mem _ (List.mem_cons_of_mem _ mem2)))
  simp only [List.drop_zero] at hab hbk
  have h := ev_less (ty := .bool) hsh hle he ha hk (ev_zero (w := sh.w)) hfa hfk (Nat.two_pow_pos _) hne hke
  rwa [List.drop_zero, List.drop_zero, lexLt_trans ns ms ks hab hbk] at h

theorem fact23 {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1), sh.lessOf le (sh.sv 0) (sh.sv 1)]
      (notT (sh.lessOf le (sh.sv 1) (sh.sv 0)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, ew, hc, he⟩ := order_parts hsh hfi hle
  obtain ⟨ns, ha, hne⟩ := int_seq_var hsh hρ mem0 he
  obtain ⟨ms, hb, hme⟩ := int_seq_var hsh hρ mem1 he
  have hfa : ns.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi ha (hp _ mem0)
  have hfb : ms.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi hb (hp _ mem1)
  have hab := prem_true (ev_less (ty := .bool) hsh hle he ha hb (ev_zero (w := sh.w)) hfa hfb (Nat.two_pow_pos _) hne hme)
    (hp _ mem2)
  simp only [List.drop_zero] at hab
  have h := ev_less (ty := .bool) hsh hle he hb ha (ev_zero (w := sh.w)) hfb hfa (Nat.two_pow_pos _) hme hne
  rw [List.drop_zero, List.drop_zero, lexLt_asymm ns ms hab] at h
  exact claim_not hsh h

theorem fact24 {fi le : Nat} (hfi : sh.fits = some fi) (hle : sh.less = some le) :
    (law [(0, .data sh.d), (1, .data sh.d)] [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1)]
      (eqB (sh.eqS (sh.sv 0) (sh.sv 1))
        (andT (notT (sh.lessOf le (sh.sv 0) (sh.sv 1))) (notT (sh.lessOf le (sh.sv 1) (sh.sv 0)))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, ew, hc, he⟩ := order_parts hsh hfi hle
  obtain ⟨ns, ha, hne⟩ := int_seq_var hsh hρ mem0 he
  obtain ⟨ms, hb, hme⟩ := int_seq_var hsh hρ mem1 he
  have hfa : ns.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi ha (hp _ mem0)
  have hfb : ms.length < 2 ^ sh.w := by simpa using fits_of hsh hc hfi hb (hp _ mem1)
  have lab := ev_less (ty := .bool) hsh hle he ha hb (ev_zero (w := sh.w)) hfa hfb (Nat.two_pow_pos _) hne hme
  have lba := ev_less (ty := .bool) hsh hle he hb ha (ev_zero (w := sh.w)) hfb hfa (Nat.two_pow_pos _) hme hne
  simp only [List.drop_zero] at lab lba
  have lhs := ev_eqv (ty := .data sh.d) ha hb
  cases hab : lexLt ns ms with
  | true =>
    rw [hab] at lab
    have hne' : ¬ seqVal (ns.map Value.int) = seqVal (ms.map Value.int) := fun h => by
      rw [seqVal_ints_inj h, lexLt_irrefl] at hab; cases hab
    rw [show decide (seqVal (ns.map Value.int) = seqVal (ms.map Value.int)) = false by simp [hne']] at lhs
    exact claim_same lhs (.iteFalse (ev_not lab) .bool)
  | false =>
    rw [hab] at lab
    cases hba : lexLt ms ns with
    | true =>
      rw [hba] at lba
      have hne' : ¬ seqVal (ns.map Value.int) = seqVal (ms.map Value.int) := fun h => by
        rw [seqVal_ints_inj h, lexLt_irrefl] at hba; cases hba
      rw [show decide (seqVal (ns.map Value.int) = seqVal (ms.map Value.int)) = false by simp [hne']] at lhs
      exact claim_same lhs (.iteTrue (ev_not lab) (ev_not lba))
    | false =>
      rw [hba] at lba
      rw [lexLt_total ns ms hab hba] at lhs
      rw [show decide (seqVal (ms.map Value.int) = seqVal (ms.map Value.int)) = true by simp] at lhs
      exact claim_same lhs (.iteTrue (ev_not lab) (ev_not lba))

-- the sequences of a mismatch fact, each fitting
theorem mismatch_parts {fi mm : Nat} (hfi : sh.fits = some fi) (hmm : sh.mismatch = some mm) {ρ : Env}
    {vars : List (Nat × Ty)} (hρ : Env.wellSorted P ρ vars) (h0 : (0, .data sh.d) ∈ vars) (h1 : (1, .data sh.d) ∈ vars)
    (hp0 : Truth P I ρ (fitsOf fi (sh.sv 0))) (hp1 : Truth P I ρ (fitsOf fi (sh.sv 1))) :
    ∃ c xs ys, sh.count = some c ∧ Eval P I ρ [] (sh.sv 0) (seqVal xs) ∧ Eval P I ρ [] (sh.sv 1) (seqVal ys) ∧
      xs.length < 2 ^ sh.w ∧ ys.length < 2 ^ sh.w ∧
      Eval P I ρ [] (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (.int (firstDiff xs ys)) := by
  obtain ⟨c, _, _, _, _, _, hc, _⟩ := shape_mismatch hsh hmm
  obtain ⟨xs, ha⟩ := seq_var hsh hρ h0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ h1
  have hfa := fits_of hsh hc hfi ha hp0
  have hfb := fits_of hsh hc hfi hb hp1
  refine ⟨c, xs, ys, hc, ha, hb, hfa, hfb, ?_⟩
  exact Eval.to (ev_mismatch (ty := lenTy sh.w) hsh hmm ha hb (ev_zero (w := sh.w)) hfa hfb (Nat.two_pow_pos _))
    (by simp)

theorem fact25 {fi mm : Nat} (hfi : sh.fits = some fi) (hmm : sh.mismatch = some mm) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)] [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1)]
      (definedness (lenTy sh.w) (.app mm (lenTy sh.w) [sh.sv 0, sh.sv 1, sh.nv 2]))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c, _, _, _, _, _, hc, _⟩ := shape_mismatch hsh hmm
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨i, hi, hiw⟩ := len_var hρ mem2
  have h := ev_mismatch (ty := lenTy sh.w) hsh hmm ha hb hi (fits_of hsh hc hfi ha (hp _ mem0))
    (fits_of hsh hc hfi hb (hp _ mem1)) hiw
  exact claim_same h h

theorem fact26 {c fi mm g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hmm : sh.mismatch = some mm)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1), sh.eqN (sh.countOf c (sh.sv 0)) (sh.countOf c (sh.sv 1))]
      (eqB (sh.eqS (sh.sv 0) (sh.sv 1))
        (.ite (sh.lt (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf c (sh.sv 0)))
          (sh.eqE (sh.getOf g (sh.sv 0) (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)))
            (sh.getOf g (sh.sv 1) (sh.mismatchOf mm (sh.sv 0) (sh.sv 1))))
          (.bool true)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c', xs, ys, hc', ha, hb, hfa, hfb, hm⟩ := mismatch_parts hsh hfi hmm hρ mem0 mem1 (hp _ mem0) (hp _ mem1)
  rw [hc] at hc'; cases hc'
  have hca := count_small hsh hc ha hfa
  have hlen := prem_eq hca (count_small hsh hc hb hfb) (hp _ mem2)
  have hle := firstDiff_le_left xs ys
  have ht := ev_lt hm hca (by omega) hfa
  have lhs := ev_eqv (ty := .data sh.d) ha hb
  by_cases hlt : firstDiff xs ys < xs.length
  · rw [show decide (firstDiff xs ys < xs.length) = true by simp [hlt]] at ht
    have hne : ¬ seqVal xs = seqVal ys := fun h => by
      rw [seqVal_inj h, firstDiff_self] at hlt; omega
    rw [show decide (seqVal xs = seqVal ys) = false by simp [hne]] at lhs
    have hv := List.getElem?_eq_getElem hlt
    have hu := List.getElem?_eq_getElem (show firstDiff xs ys < ys.length by omega)
    have ga := ev_get (ty := sh.elem) hsh hc hg ha hm hfa hv
    have gb := ev_get (ty := sh.elem) hsh hc hg hb hm hfb hu
    have he := ev_eqv (ty := sh.elem) ga gb
    rw [show decide (xs[firstDiff xs ys] = ys[firstDiff xs ys]) = false by simp [firstDiff_differ xs ys _ _ hv hu]] at he
    exact claim_same lhs (.iteTrue ht he)
  · rw [show decide (firstDiff xs ys < xs.length) = false by simp [hlt]] at ht
    have heq := firstDiff_eq xs ys hlen (by omega)
    rw [heq, show decide (seqVal ys = seqVal ys) = true by simp] at lhs
    exact claim_same lhs (.iteFalse ht .bool)

theorem fact27 {c fi mm : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hmm : sh.mismatch = some mm) :
    (law [(0, .data sh.d), (1, .data sh.d)] [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1)]
      (andT (sh.le (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf c (sh.sv 0)))
        (sh.le (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf c (sh.sv 1))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c', xs, ys, hc', ha, hb, hfa, hfb, hm⟩ := mismatch_parts hsh hfi hmm hρ mem0 mem1 (hp _ mem0) (hp _ mem1)
  rw [hc] at hc'; cases hc'
  have h1 := firstDiff_le_left xs ys
  have h2 := firstDiff_le_right xs ys
  have la := ev_le hm (count_small hsh hc ha hfa) (by omega) hfa
  have lb := ev_le hm (count_small hsh hc hb hfb) (by omega) hfb
  rw [show decide (firstDiff xs ys ≤ xs.length) = true by simp [h1]] at la
  rw [show decide (firstDiff xs ys ≤ ys.length) = true by simp [h2]] at lb
  exact .iteTrue la lb

theorem fact28 {c fi mm g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hmm : sh.mismatch = some mm)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1), sh.lt (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf c (sh.sv 0)),
        sh.lt (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf c (sh.sv 1))]
      (notT (sh.eqE (sh.getOf g (sh.sv 0) (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)))
        (sh.getOf g (sh.sv 1) (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨c', xs, ys, hc', ha, hb, hfa, hfb, hm⟩ := mismatch_parts hsh hfi hmm hρ mem0 mem1 (hp _ mem0) (hp _ mem1)
  rw [hc] at hc'; cases hc'
  have hle := firstDiff_le_left xs ys
  have hla := prem_lt hm (count_small hsh hc ha hfa) (by omega) hfa (hp _ mem2)
  have hlb := prem_lt hm (count_small hsh hc hb hfb) (by omega) hfb (hp _ (List.mem_cons_of_mem _ mem2))
  have hv := List.getElem?_eq_getElem hla
  have hu := List.getElem?_eq_getElem hlb
  have ga := ev_get (ty := sh.elem) hsh hc hg ha hm hfa hv
  have gb := ev_get (ty := sh.elem) hsh hc hg hb hm hfb hu
  have hne := firstDiff_differ xs ys _ _ hv hu
  have h := ev_eqv (ty := sh.elem) ga gb
  rw [show decide (xs[firstDiff xs ys] = ys[firstDiff xs ys]) = false by simp [hne]] at h
  exact claim_not hsh h

theorem fact29 {c fi f : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hf : sh.set = some f) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)]
      [fitsOf fi (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqN (sh.countOf c (sh.setOf f (sh.sv 0) (sh.nv 1) (sh.ev 2))) (sh.countOf c (sh.sv 0)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨i, hi, hiw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hlt := prem_lt hi (count_small hsh hc hs hfit) hiw hfit (hp _ mem1)
  have hset := ev_set (ty := .data sh.d) hsh hc hf hs hi (any_var (x := 2) (ty := sh.elem)) hfit hlt
  exact claim_eq_int (ev_count hsh hc hset) (ev_count hsh hc hs) (by rw [List.length_set])

theorem fact30 {c fi f g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hf : sh.set = some f)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem), (3, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0)), sh.lt (sh.nv 3) (sh.countOf c (sh.sv 0))]
      (sh.eqE (sh.getOf g (sh.setOf f (sh.sv 0) (sh.nv 1) (sh.ev 2)) (sh.nv 3))
        (.ite (sh.eqN (sh.nv 3) (sh.nv 1)) (sh.ev 2) (sh.getOf g (sh.sv 0) (sh.nv 3))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨i, hi, hiw⟩ := len_var hρ mem1
  obtain ⟨j, hj, hjw⟩ := len_var hρ (List.mem_cons_of_mem _ mem2)
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hlt := prem_lt hi (count_small hsh hc hs hfit) hiw hfit (hp _ mem1)
  have hjt := prem_lt hj (count_small hsh hc hs hfit) hjw hfit (hp _ mem2)
  have hset := ev_set (ty := .data sh.d) hsh hc hf hs hi (any_var (x := 2) (ty := sh.elem)) hfit hlt
  have hslen : (xs.set i (ρ 2)).length < 2 ^ sh.w := by simpa using hfit
  have ht : Eval P I ρ [] (sh.eqN (sh.nv 3) (sh.nv 1)) (.bool (j == i)) := .bin hj hi (by simp [applyBin])
  by_cases hji : j = i
  · subst hji
    rw [show (j == j) = true by simp] at ht
    have hv : (xs.set j (ρ 2))[j]? = some (ρ 2) := by simp [hlt]
    exact claim_same (ev_get hsh hc hg hset hj hslen hv) (.iteTrue ht any_var)
  · rw [show (j == i) = false by simp [hji]] at ht
    have hv : (xs.set i (ρ 2))[j]? = some xs[j] := by
      rw [List.getElem?_set_ne (Ne.symm hji)]; exact List.getElem?_eq_getElem hjt
    exact claim_same (ev_get hsh hc hg hset hj hslen hv)
      (.iteFalse ht (ev_get hsh hc hg hs hj hfit (List.getElem?_eq_getElem hjt)))

theorem fact31 {ct : Nat} (hct : sh.cat = some ct) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, .data sh.d)] []
      (sh.eqS (sh.catOf ct (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.sv 2))
        (sh.catOf ct (sh.sv 0) (sh.catOf ct (sh.sv 1) (sh.sv 2))))).Holds P I := by
  intro ρ hρ _
  obtain ⟨xs, ha⟩ := seq_var (I := I) hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var (I := I) hsh hρ mem1
  obtain ⟨zs, hc⟩ := seq_var (I := I) hsh hρ mem2
  have l := ev_cat (I := I) (ty := .data sh.d) hsh hct (ev_cat (ty := .data sh.d) hsh hct ha hb) hc
  have r := ev_cat (I := I) (ty := .data sh.d) hsh hct ha (ev_cat (ty := .data sh.d) hsh hct hb hc)
  rw [List.append_assoc] at l
  exact claim_same l r

theorem fact32 {ct : Nat} (hct : sh.cat = some ct) :
    (law [(0, .data sh.d)] [] (sh.eqS (sh.catOf ct (sh.sv 0) sh.empty) (sh.sv 0))).Holds P I := by
  intro ρ hρ _
  obtain ⟨xs, ha⟩ := seq_var (I := I) hsh hρ mem0
  have h := ev_cat (ty := .data sh.d) hsh hct (ys := []) ha (show Eval P I ρ [] sh.empty (seqVal []) from .ctor .nil)
  rw [List.append_nil] at h
  exact claim_same h ha

theorem fact33 {ct : Nat} (hct : sh.cat = some ct) :
    (law [(0, .data sh.d)] [] (sh.eqS (sh.catOf ct sh.empty (sh.sv 0)) (sh.sv 0))).Holds P I := by
  intro ρ hρ _
  obtain ⟨xs, ha⟩ := seq_var (I := I) hsh hρ mem0
  have h := ev_cat (ty := .data sh.d) hsh hct (xs := []) (show Eval P I ρ [] sh.empty (seqVal []) from .ctor .nil) ha
  rw [List.nil_append] at h
  exact claim_same h ha

theorem fact34 {c fi ct tk dr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (htk : sh.take = some tk) (hdr : sh.drop = some dr) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.le (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.catOf ct (sh.takeOf tk (sh.sv 0) (sh.nv 1)) (sh.dropOf dr (sh.sv 0) (sh.nv 1))) (sh.sv 0))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have h := ev_cat (ty := .data sh.d) hsh hct (ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw)
    (ev_drop (ty := .data sh.d) hsh hc hdr hs hn hfit hnw)
  rw [List.take_append_drop] at h
  exact claim_same h hs

theorem fact35 {c fi gr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, sh.elem)] [fitsOf fi (sh.sv 0)]
      (fitsOf fi (sh.growOf gr (sh.sv 0) (sh.ev 1)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  refine fits_val hsh hc hfi (ev_grow (ty := .data sh.d) hsh hgr hs any_var) ?_
  split
  · rename_i h
    rw [mod_small hfit] at h
    simp only [List.length_append, List.length_singleton]
    omega
  · exact hfit

theorem fact36 {c gr : Nat} (hc : sh.count = some c) (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, sh.elem)] [sh.lt (sh.countOf c (sh.sv 0)) sh.top]
      (sh.eqS (sh.growOf gr (sh.sv 0) (sh.ev 1)) (.ctor sh.d 1 [sh.sv 0, sh.ev 1]))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  have hpow := Nat.two_pow_pos sh.w
  have hlt := prem_lt (ev_count hsh hc hs) ev_top (lt_pow _) (by omega) (hp _ mem0)
  have h := ev_grow (ty := .data sh.d) hsh hgr hs (any_var (x := 1) (ty := sh.elem))
  rw [if_pos hlt, seqVal_snoc] at h
  exact claim_same h (.ctor (.cons hs (.cons any_var .nil)))

theorem fact37 {c fi tk g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), fitsOf fi (sh.sv 1), sh.lt (sh.nv 2) (sh.countOf c (sh.sv 0)),
        sh.lt (sh.nv 2) (sh.countOf c (sh.sv 1))]
      (eqB (sh.eqS (sh.takeOf tk (sh.sv 0) (sh.add (sh.nv 2) (.int (lenTy sh.w) 1)))
          (sh.takeOf tk (sh.sv 1) (sh.add (sh.nv 2) (.int (lenTy sh.w) 1))))
        (andT (sh.eqS (sh.takeOf tk (sh.sv 0) (sh.nv 2)) (sh.takeOf tk (sh.sv 1) (sh.nv 2)))
          (sh.eqE (sh.getOf g (sh.sv 0) (sh.nv 2)) (sh.getOf g (sh.sv 1) (sh.nv 2)))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem2
  have hfa := fits_of hsh hc hfi ha (hp _ mem0)
  have hfb := fits_of hsh hc hfi hb (hp _ mem1)
  have hla := prem_lt hn (count_small hsh hc ha hfa) hnw hfa (hp _ mem2)
  have hlb := prem_lt hn (count_small hsh hc hb hfb) hnw hfb (hp _ (List.mem_cons_of_mem _ mem2))
  have h1 : Eval P I ρ [] (.int (lenTy sh.w) 1) (.int 1) := by
    have h := (eval_lenLit (P := P) (I := I) (ρ := ρ) (stk := []) (w := sh.w) (n := 1))
    rwa [mod_small (show 1 < 2 ^ sh.w by omega)] at h
  have hs := ev_add (w := sh.w) hn h1
  rw [mod_small (show n + 1 < 2 ^ sh.w by omega)] at hs
  have ta1 := ev_take (ty := .data sh.d) hsh hc htk ha hs hfa (by omega)
  have tb1 := ev_take (ty := .data sh.d) hsh hc htk hb hs hfb (by omega)
  have ta := ev_take (ty := .data sh.d) hsh hc htk ha hn hfa hnw
  have tb := ev_take (ty := .data sh.d) hsh hc htk hb hn hfb hnw
  have hva := List.getElem?_eq_getElem hla
  have hvb := List.getElem?_eq_getElem hlb
  rw [List.take_add_one, hva, Option.toList_some, seqVal_snoc] at ta1
  rw [List.take_add_one, hvb, Option.toList_some, seqVal_snoc] at tb1
  have ga := ev_get (ty := sh.elem) hsh hc hg ha hn hfa hva
  have gb := ev_get (ty := sh.elem) hsh hc hg hb hn hfb hvb
  have lhs := ev_eqv (ty := .data sh.d) ta1 tb1
  have c1 := ev_eqv (ty := .data sh.d) ta tb
  have c2 := ev_eqv (ty := sh.elem) ga gb
  by_cases hab : seqVal (xs.take n) = seqVal (ys.take n)
  · rw [show decide (seqVal (xs.take n) = seqVal (ys.take n)) = true by simp [hab]] at c1
    rw [hab] at lhs
    have e : decide (Value.data 1 [seqVal (ys.take n), xs[n]] = Value.data 1 [seqVal (ys.take n), ys[n]]) =
        decide (xs[n] = ys[n]) := by simp
    rw [e] at lhs
    exact claim_same lhs (.iteTrue c1 c2)
  · rw [show decide (seqVal (xs.take n) = seqVal (ys.take n)) = false by simp [hab]] at c1
    have e : decide (Value.data 1 [seqVal (xs.take n), xs[n]] = Value.data 1 [seqVal (ys.take n), ys[n]]) = false := by
      simp only [decide_eq_false_iff_not, Value.data.injEq, List.cons.injEq, true_and, and_true, not_and]
      intro h; exact absurd h hab
    rw [e] at lhs
    exact claim_same lhs (.iteFalse c1 .bool)

theorem fact38 {c fi tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.eqN (sh.nv 1) (.int (lenTy sh.w) 0)]
      (sh.eqS (sh.takeOf tk (sh.sv 0) (sh.nv 1)) sh.empty)).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have he := prem_eq hn ev_zero (hp _ mem1)
  subst he
  have ht := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  rw [List.take_zero] at ht
  exact claim_same ht (show Eval P I ρ [] sh.empty (seqVal []) from .ctor .nil)

theorem fact39 {c fi tk g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0))]
      (sh.eqS (.ctor sh.d 1 [sh.takeOf tk (sh.sv 0) (sh.nv 1), sh.getOf g (sh.sv 0) (sh.nv 1)])
        (sh.takeOf tk (sh.sv 0) (sh.add (sh.nv 1) (.int (lenTy sh.w) 1))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hlt := prem_lt hn (count_small hsh hc hs hfit) hnw hfit (hp _ mem1)
  have h1 : Eval P I ρ [] (.int (lenTy sh.w) 1) (.int 1) := by
    have h := (eval_lenLit (P := P) (I := I) (ρ := ρ) (stk := []) (w := sh.w) (n := 1))
    rwa [mod_small (show 1 < 2 ^ sh.w by omega)] at h
  have hsum := ev_add (w := sh.w) hn h1
  rw [mod_small (show n + 1 < 2 ^ sh.w by omega)] at hsum
  have t1 := ev_take (ty := .data sh.d) hsh hc htk hs hsum hfit (by omega)
  have hv := List.getElem?_eq_getElem hlt
  rw [List.take_add_one, hv, Option.toList_some, seqVal_snoc] at t1
  have t0 := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have ga := ev_get (ty := sh.elem) hsh hc hg hs hn hfit hv
  exact claim_same (.ctor (.cons t0 (.cons ga .nil))) t1

theorem fact40 {c fi tk g : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hg : sh.get = some g) :
    (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)]
      [fitsOf fi (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf c (sh.sv 0)),
        sh.eqN (sh.add (sh.nv 1) (.int (lenTy sh.w) 1)) (sh.countOf c (sh.sv 0))]
      (eqB (sh.eqS (.ctor sh.d 1 [sh.takeOf tk (sh.sv 0) (sh.nv 1), sh.ev 2]) (sh.sv 0))
        (sh.eqE (sh.ev 2) (sh.getOf g (sh.sv 0) (sh.nv 1))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem1
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hlt := prem_lt hn (count_small hsh hc hs hfit) hnw hfit (hp _ mem1)
  have h1 : Eval P I ρ [] (.int (lenTy sh.w) 1) (.int 1) := by
    have h := (eval_lenLit (P := P) (I := I) (ρ := ρ) (stk := []) (w := sh.w) (n := 1))
    rwa [mod_small (show 1 < 2 ^ sh.w by omega)] at h
  have hsum := ev_add (w := sh.w) hn h1
  rw [mod_small (show n + 1 < 2 ^ sh.w by omega)] at hsum
  have hlen : n + 1 = xs.length := prem_eq hsum (count_small hsh hc hs hfit) (hp _ mem2)
  have t0 := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have hv := List.getElem?_eq_getElem hlt
  have ga := ev_get (ty := sh.elem) hsh hc hg hs hn hfit hv
  have hxs : xs = xs.take n ++ [xs[n]] := by
    have h := List.take_add_one (l := xs) (i := n)
    rw [hv, Option.toList_some, List.take_of_length_le (by omega)] at h
    exact h
  have hc0 : Eval P I ρ [] (.ctor sh.d 1 [sh.takeOf tk (sh.sv 0) (sh.nv 1), sh.ev 2]) (.data 1 [seqVal (xs.take n), ρ 2]) :=
    .ctor (.cons t0 (.cons any_var .nil))
  have lhs := ev_eqv (ty := .data sh.d) hc0 hs
  have rhs := ev_eqv (ty := sh.elem) (any_var (x := 2) (ty := sh.elem)) ga
  have e : decide (Value.data 1 [seqVal (xs.take n), ρ 2] = seqVal xs) = decide (ρ 2 = xs[n]) := by
    have hseq : seqVal xs = Value.data 1 [seqVal (xs.take n), xs[n]] := by
      conv => lhs; rw [hxs]
      exact seqVal_snoc _ _
    rw [hseq]
    simp
  rw [e] at lhs
  exact claim_same lhs rhs

theorem fact41 {c fi tk gr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (htk : sh.take = some tk)
    (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.le (sh.nv 2) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.takeOf tk (sh.growOf gr (sh.sv 0) (sh.ev 1)) (sh.nv 2)) (sh.takeOf tk (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hle := prem_le hn (count_small hsh hc hs hfit) hnw hfit (hp _ mem1)
  have rhs := ev_take (ty := .data sh.d) hsh hc htk hs hn hfit hnw
  have hgw := ev_grow (ty := .data sh.d) hsh hgr hs (any_var (x := 1) (ty := sh.elem))
  rw [mod_small hfit] at hgw
  by_cases h : xs.length < 2 ^ sh.w - 1
  · rw [if_pos h] at hgw
    have lhs := ev_take (ty := .data sh.d) hsh hc htk hgw hn (by simp; omega) hnw
    rw [List.take_append_of_le_length hle] at lhs
    exact claim_same lhs rhs
  · rw [if_neg h] at hgw
    exact claim_same (ev_take (ty := .data sh.d) hsh hc htk hgw hn hfit hnw) rhs

theorem fact42 {c fi g gr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hg : sh.get = some g)
    (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)] [fitsOf fi (sh.sv 0), sh.lt (sh.nv 2) (sh.countOf c (sh.sv 0))]
      (sh.eqE (sh.getOf g (sh.growOf gr (sh.sv 0) (sh.ev 1)) (sh.nv 2)) (sh.getOf g (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨j, hj, hjw⟩ := len_var hρ mem2
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hlt := prem_lt hj (count_small hsh hc hs hfit) hjw hfit (hp _ mem1)
  have hv : xs[j]? = some (xs[j]'hlt) := List.getElem?_eq_getElem hlt
  have rhs := ev_get (ty := sh.elem) hsh hc hg hs hj hfit hv
  have hgw := ev_grow (ty := .data sh.d) hsh hgr hs (any_var (x := 1) (ty := sh.elem))
  rw [mod_small hfit] at hgw
  by_cases h : xs.length < 2 ^ sh.w - 1
  · rw [if_pos h] at hgw
    have hv' : (xs ++ [ρ 1])[j]? = some (xs[j]'hlt) := by rw [List.getElem?_append_left hlt]; exact hv
    exact claim_same (ev_get hsh hc hg hgw hj (by simp; omega) hv') rhs
  · rw [if_neg h] at hgw
    exact claim_same (ev_get hsh hc hg hgw hj hfit hv) rhs

theorem fact43 {c fi dr gr : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hdr : sh.drop = some dr)
    (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)]
      [fitsOf fi (sh.sv 0), sh.lt (sh.countOf c (sh.sv 0)) sh.top, sh.le (sh.nv 2) (sh.countOf c (sh.sv 0))]
      (sh.eqS (sh.dropOf dr (sh.growOf gr (sh.sv 0) (sh.ev 1)) (sh.nv 2))
        (.ctor sh.d 1 [sh.dropOf dr (sh.sv 0) (sh.nv 2), sh.ev 1]))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, hs⟩ := seq_var hsh hρ mem0
  obtain ⟨k, hk, hkw⟩ := len_var hρ mem2
  have hpow := Nat.two_pow_pos sh.w
  have hfit := fits_of hsh hc hfi hs (hp _ mem0)
  have hcnt := count_small hsh hc hs hfit
  have htop := prem_lt hcnt ev_top hfit (by omega) (hp _ mem1)
  have hle := prem_le hk hcnt hkw hfit (hp _ mem2)
  have hgw := ev_grow (ty := .data sh.d) hsh hgr hs (any_var (x := 1) (ty := sh.elem))
  rw [mod_small hfit, if_pos htop] at hgw
  have lhs := ev_drop (ty := .data sh.d) hsh hc hdr hgw hk (by simp; omega) hkw
  rw [List.drop_append_of_le_length hle, seqVal_snoc] at lhs
  exact claim_same lhs (.ctor (.cons (ev_drop (ty := .data sh.d) hsh hc hdr hs hk hfit hkw) (.cons any_var .nil)))

theorem fact44 {c ct gr : Nat} (hc : sh.count = some c) (hct : sh.cat = some ct) (hgr : sh.grow = some gr) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, sh.elem)] [sh.lt (sh.countOf c (sh.sv 1)) sh.top]
      (sh.eqS (sh.catOf ct (sh.sv 0) (sh.growOf gr (sh.sv 1) (sh.ev 2)))
        (.ctor sh.d 1 [sh.catOf ct (sh.sv 0) (sh.sv 1), sh.ev 2]))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  have hpow := Nat.two_pow_pos sh.w
  have htop := prem_lt (ev_count hsh hc hb) ev_top (lt_pow _) (by omega) (hp _ mem0)
  have hgw := ev_grow (ty := .data sh.d) hsh hgr hb (any_var (x := 2) (ty := sh.elem))
  rw [if_pos htop] at hgw
  have lhs := ev_cat (ty := .data sh.d) hsh hct ha hgw
  rw [← List.append_assoc, seqVal_snoc] at lhs
  exact claim_same lhs (.ctor (.cons (ev_cat (ty := .data sh.d) hsh hct ha hb) (.cons any_var .nil)))

theorem fact45 {c fi ct tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.le (sh.nv 2) (sh.countOf c (sh.sv 0))])
      (sh.eqS (sh.takeOf tk (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.takeOf tk (sh.sv 0) (sh.nv 2)))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem2
  obtain ⟨hfa, _, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have hle := prem_le hn (count_small hsh hc ha hfa) hnw hfa (hp _ (List.mem_append_right _ mem0))
  have lhs := ev_take (ty := .data sh.d) hsh hc htk (ev_cat (ty := .data sh.d) hsh hct ha hb) hn
    (by simpa using hsum) hnw
  rw [List.take_append_of_le_length hle] at lhs
  exact claim_same lhs (ev_take hsh hc htk ha hn hfa hnw)

theorem fact46 {c fi ct tk : Nat} (hc : sh.count = some c) (hfi : sh.fits = some fi) (hct : sh.cat = some ct)
    (htk : sh.take = some tk) :
    (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable c fi ++ [sh.le (sh.countOf c (sh.sv 0)) (sh.nv 2)])
      (sh.eqS (sh.takeOf tk (sh.catOf ct (sh.sv 0) (sh.sv 1)) (sh.nv 2))
        (sh.catOf ct (sh.sv 0) (sh.takeOf tk (sh.sv 1) (sh.sub (sh.nv 2) (sh.countOf c (sh.sv 0))))))).Holds P I := by
  intro ρ hρ hp
  obtain ⟨xs, ha⟩ := seq_var hsh hρ mem0
  obtain ⟨ys, hb⟩ := seq_var hsh hρ mem1
  obtain ⟨n, hn, hnw⟩ := len_var hρ mem2
  obtain ⟨hfa, hfb, hsum⟩ := joinable_of hsh hc hfi (fun p h => hp p (List.mem_append_left _ h)) ha hb
  have hca := count_small hsh hc ha hfa
  have hle := prem_le hca hn hfa hnw (hp _ (List.mem_append_right _ mem0))
  have lhs := ev_take (ty := .data sh.d) hsh hc htk (ev_cat (ty := .data sh.d) hsh hct ha hb) hn
    (by simpa using hsum) hnw
  rw [List.take_append, List.take_of_length_le hle] at lhs
  have rhs := ev_cat (ty := .data sh.d) hsh hct ha
    (ev_take (ty := .data sh.d) hsh hc htk hb (ev_sub hn hca hnw hle) hfb (by omega))
  exact claim_same lhs rhs

end theory

-- every fact the theory states holds
theorem fact_holds {sh : SeqShape} (hsh : seqShapeOk P sh = true) :
    ∀ (k : Nat) (L : Law), sh.fact k = some L → L.Holds P I := by
  intro k L hk
  match k with
  | 0 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.get <;> simp [h0, h1] at hk
    subst hk
    exact fact0 hsh h0 h1
  | 1 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.set <;> simp [h0, h1] at hk
    subst hk
    exact fact1 hsh h0 h1
  | 2 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact2 hsh h0 h1 h2
  | 3 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.drop <;> simp [h0, h1] at hk
    subst hk
    exact fact3 hsh h0 h1
  | 4 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact4 hsh h0 h1 h2
  | 5 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact5 hsh h0 h1 h2
  | 6 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> cases h3 : sh.get <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact6 hsh h0 h1 h2 h3
  | 7 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact7 hsh h0 h1 h2
  | 8 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact8 hsh h0 h1 h2
  | 9 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact9 hsh h0 h1 h2
  | 10 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact10 hsh h0 h1 h2
  | 11 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.get <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact11 hsh h0 h1 h2 h3
  | 12 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact12 hsh h0 h1 h2
  | 13 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.drop <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact13 hsh h0 h1 h2 h3
  | 14 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.cat <;> simp [h0, h1] at hk
    subst hk
    exact fact14 hsh h0 h1
  | 15 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact15 hsh h0 h1 h2
  | 16 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.take <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact16 hsh h0 h1 h2 h3
  | 17 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.drop <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact17 hsh h0 h1 h2 h3
  | 18 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.get <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact18 hsh h0 h1 h2 h3
  | 19 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.get <;> simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact19 hsh h0 h1 h2 h3
  | 20 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.less <;> simp [h0, h1] at hk
    subst hk
    exact fact20 hsh h0 h1
  | 21 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.less <;> simp [h0, h1] at hk
    subst hk
    exact fact21 hsh h0 h1
  | 22 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.less <;> simp [h0, h1] at hk
    subst hk
    exact fact22 hsh h0 h1
  | 23 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.less <;> simp [h0, h1] at hk
    subst hk
    exact fact23 hsh h0 h1
  | 24 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.less <;> simp [h0, h1] at hk
    subst hk
    exact fact24 hsh h0 h1
  | 25 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.fits <;> cases h1 : sh.mismatch <;> simp [h0, h1] at hk
    subst hk
    exact fact25 hsh h0 h1
  | 26 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.mismatch <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact26 hsh h0 h1 h2 h3
  | 27 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.mismatch <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact27 hsh h0 h1 h2
  | 28 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.mismatch <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact28 hsh h0 h1 h2 h3
  | 29 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.set <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact29 hsh h0 h1 h2
  | 30 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.set <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact30 hsh h0 h1 h2 h3
  | 31 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.cat <;> simp [h0] at hk
    subst hk
    exact fact31 hsh h0
  | 32 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.cat <;> simp [h0] at hk
    subst hk
    exact fact32 hsh h0
  | 33 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.cat <;> simp [h0] at hk
    subst hk
    exact fact33 hsh h0
  | 34 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.take <;> cases h4 : sh.drop <;>
      simp [h0, h1, h2, h3, h4] at hk
    subst hk
    exact fact34 hsh h0 h1 h2 h3 h4
  | 35 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.grow <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact35 hsh h0 h1 h2
  | 36 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.grow <;> simp [h0, h1] at hk
    subst hk
    exact fact36 hsh h0 h1
  | 37 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact37 hsh h0 h1 h2 h3
  | 38 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact38 hsh h0 h1 h2
  | 39 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact39 hsh h0 h1 h2 h3
  | 40 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.get <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact40 hsh h0 h1 h2 h3
  | 41 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.take <;> cases h3 : sh.grow <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact41 hsh h0 h1 h2 h3
  | 42 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.get <;> cases h3 : sh.grow <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact42 hsh h0 h1 h2 h3
  | 43 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.drop <;> cases h3 : sh.grow <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact43 hsh h0 h1 h2 h3
  | 44 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.cat <;> cases h2 : sh.grow <;> simp [h0, h1, h2] at hk
    subst hk
    exact fact44 hsh h0 h1 h2
  | 45 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.take <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact45 hsh h0 h1 h2 h3
  | 46 =>
    simp only [SeqShape.fact] at hk
    cases h0 : sh.count <;> cases h1 : sh.fits <;> cases h2 : sh.cat <;> cases h3 : sh.take <;>
      simp [h0, h1, h2, h3] at hk
    subst hk
    exact fact46 hsh h0 h1 h2 h3
  | _ + 47 => simp [SeqShape.fact] at hk

end EchoKernel.SeqSound
