import EchoKernel.Logic.Linear
import EchoKernel.Builder.Steps

/-
the untrusted half of the linear rule: Fourier-Motzkin elimination that keeps, for every row it
makes, the multiplier of each fact it came from. a row with no variable left and a positive
constant is a refutation, and its multipliers are the certificate `Linear.lean` checks
-/

namespace EchoKernel.Builder
open EchoKernel

structure FMRow where
  coefs : List Int
  const : Int
  mult : List Nat

def padTo (n : Nat) (cs : List Int) : List Int := (cs ++ List.replicate n 0).take n

def coefAt (cs : List Int) (j : Nat) : Int := cs[j]?.getD 0

def FMRow.add (a b : FMRow) (ka kb : Nat) : FMRow :=
  ⟨(a.coefs.zip b.coefs).map (fun (x, y) => ka * x + kb * y), ka * a.const + kb * b.const,
    (a.mult.zip b.mult).map (fun (x, y) => ka * x + kb * y)⟩

-- a nonnegative combination of `rows` with every coefficient zero and a constant of at least one. each
-- row it makes is a step of the law's count, as normalizing is: the deadline is no bound to rely on
partial def fourierMotzkin (n : Nat) (rows : List FMRow) (limit : Nat) : Option (List Nat) :=
  match rows.find? (fun r => r.coefs.all (· == 0) && decide (1 ≤ r.const)) with
  | some r => some r.mult
  | none =>
    let rows := rows.filter (fun r => !(r.coefs.all (· == 0)))
    let live := (List.range n).filter fun j => rows.any (coefAt ·.coefs j != 0)
    match live with
    | [] => none
    | first :: _ =>
      -- the variable whose elimination makes fewest rows
      let cost := fun j => (rows.filter (coefAt ·.coefs j > 0)).length * (rows.filter (coefAt ·.coefs j < 0)).length
      let j := live.foldl (fun best j => if cost j < cost best then j else best) first
      let pos := rows.filter (coefAt ·.coefs j > 0)
      let neg := rows.filter (coefAt ·.coefs j < 0)
      let zero := rows.filter (coefAt ·.coefs j == 0)
      let next := zero ++ pos.flatMap fun p => neg.map fun q =>
        FMRow.add p q (coefAt q.coefs j).natAbs (coefAt p.coefs j).natAbs
      if next.length > limit || !spendMany next next.length then none else fourierMotzkin n next limit

def linVarsOf (L : Lin) : List Nat := (L.coefs.zipIdx.filter (·.1 != 0)).map (·.2)

-- the facts that share a variable with the seed, through one another: the rest cannot help
partial def connected (facts : List Lin) (seen : List Nat) : List Nat :=
  let more := facts.flatMap fun L =>
    let vs := linVarsOf L
    if vs.any seen.contains then vs.filter (!seen.contains ·) else []
  let more := more.eraseDups
  if more.isEmpty then seen else connected facts (seen ++ more)

def unitMult (m i : Nat) : List Nat := (List.range m).map fun k => if k = i then 1 else 0

-- the facts as rows, those that reach the seed's variables only, each its own multiplier
def rowsFor (facts : List Lin) (seed : List Nat) : Nat × List FMRow :=
  let reach := connected facts seed
  let n := facts.foldl (fun n L => max n L.coefs.length) 0
  let rows := facts.zipIdx.filterMap fun (L, i) =>
    if (linVarsOf L).all reach.contains then some ⟨padTo n L.coefs, L.const, unitMult facts.length i⟩ else none
  (n, rows)

def k_fmLimit : Nat := 800

-- `T ≤ 0` from the facts, as `derives` checks it: `T ≥ 1` among them combines to `1 ≤ 0`
def findDerive (K : List Lin) (T : Lin) : Option LinCombo := do
  let negT := (T.scale (-1)).add (Lin.lit 1)
  let all := K ++ [negT]
  let (n, rows) := rowsFor all (linVarsOf negT)
  let mult ← fourierMotzkin n rows k_fmLimit
  let combo : LinCombo := ⟨mult.take K.length, mult.getD K.length 0⟩
  if derives K combo.lams combo.mu T then some combo else none

-- the facts cannot all hold
def findRefute (K : List Lin) (seed : List Lin) : Option (List Nat) := do
  let (n, rows) := rowsFor K (seed.flatMap linVarsOf)
  let mult ← fourierMotzkin n rows k_fmLimit
  if linRefutes K mult then some mult else none

def linSideOf (K : List Lin) (w : Nat) (A : Lin) : Option LinSide := do
  let lo ← findDerive K (A.scale (-1))
  let hi ← findDerive K (A.add (Lin.top w))
  some ⟨lo, hi⟩

-- the goal from the facts of one branch, `added` being what the branch took in beyond the bounds
def linCloseFor (Γ : Ctx) (xs : List Nat) (goal : Term) (K added : List Lin) : Option LinCert :=
  match goal with
  | .bool false => do
    let r ← findRefute K added
    some (.close [] [r])
  | _ => do
    let c ← linCmp Γ xs goal
    let sa ← linSideOf K c.w c.a
    let sb ← linSideOf K c.w c.b
    let refutations ← (relFacts c.a c.b c.rel (!c.pos)).mapM fun alt => findRefute (K ++ alt) alt
    some (.close [sa, sb] refutations)

-- how many two-way facts one certificate may split on, one inside another
def k_linSplits : Nat := 2

-- every one-way comparison taken in once its sides are shown inside the sort, then the goal; where
-- that fails, a two-way one that shares a variable with the goal or the branch splits it in two
partial def linSearch (Γ : Ctx) (xs : List Nat) (goal : Term) (seed : List Nat) (splits : Nat)
    (K added : List Lin) (pending : List (Nat × Cmp)) : Option LinCert :=
  let next := pending.findSome? fun (i, c) =>
    match relFacts c.a c.b c.rel c.pos with
    | [alt] => do
      let sa ← linSideOf K c.w c.a
      let sb ← linSideOf K c.w c.b
      some (i, sa, sb, alt)
    | _ => none
  match next with
  | some (i, sa, sb, alt) =>
    (linSearch Γ xs goal seed splits (K ++ alt) (added ++ alt) (pending.filter (·.1 != i))).map (.take i sa sb)
  | none =>
    linCloseFor Γ xs goal K added <|>
    if splits == 0 then none else
    let near := seed ++ added.flatMap linVarsOf
    pending.findSome? fun (i, c) =>
      match relFacts c.a c.b c.rel c.pos with
      | [a1, a2] =>
        if !(linVarsOf (c.a.sub c.b)).any near.contains then none else do
        let sa ← linSideOf K c.w c.a
        let sb ← linSideOf K c.w c.b
        let rest := pending.filter (·.1 != i)
        let l ← linSearch Γ xs goal seed (splits - 1) (K ++ a1) (added ++ a1) rest
        let r ← linSearch Γ xs goal seed (splits - 1) (K ++ a2) (added ++ a2) rest
        some (.split i sa sb l r)
      | _ => none

-- the certificate for `goal` from the templates: none where the facts do not reach it
def linCertFor (Γ : Ctx) (xs : List Nat) (templates : List Term) (goal : Term) : Option LinCert := do
  let K0 ← linBounds Γ xs 0
  -- a template that is `false` contradicts the rest on its own
  let none' : LinSide := ⟨⟨[], 0⟩, ⟨[], 0⟩⟩
  match templates.zipIdx.find? (fun (p, _) => p matches .bool false) with
  | some (_, i) => some (.take i none' none' (.close [] []))
  | none =>
  let pending := templates.zipIdx.filterMap fun (p, i) => (linCmp Γ xs p).map (i, ·)
  let seed := match linCmp Γ xs goal with
    | some c => linVarsOf (c.a.sub c.b)
    | none => []
  let cert ← linSearch Γ xs goal seed k_linSplits K0 [] pending
  if linCheck Γ xs templates goal cert then some cert else none

end EchoKernel.Builder
