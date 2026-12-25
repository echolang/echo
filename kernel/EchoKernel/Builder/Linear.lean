import EchoKernel.Logic.Linear
import EchoKernel.Builder.Steps
import EchoKernel.Wire
import Std.Data.HashMap
import Std.Data.HashSet

/-
the untrusted half of the linear rule: Fourier-Motzkin elimination that keeps, for every row it
makes, the multiplier of each fact it came from. a row with no variable left and a positive
constant is a refutation, and its multipliers are the certificate `Linear.lean` checks
-/

namespace EchoKernel.Builder
open EchoKernel

-- a row's multipliers are sparse: each fact it came from with its multiplier, by ascending index, and
-- `width` the length of the dense list they stand for
structure FMRow where
  -- dense, every row of one elimination as long: a coefficient is read by its index
  coefs : Array Int
  const : Int
  mult : List (Nat × Nat)
  width : Nat

def padTo' (n : Nat) (cs : List Nat) : List Nat := (cs ++ List.replicate n 0).take n

def coefAt (cs : Array Int) (j : Nat) : Int := cs[j]?.getD 0

-- a fact's coefficients as a row of `n`, zero past its own
def rowCoefs (n : Nat) (cs : List Int) : Array Int := Id.run do
  let mut out : Array Int := Array.replicate n 0
  let mut j := 0
  for c in cs do
    if j < n then out := out.set! j c
    j := j + 1
  return out

-- a row divided by what its coefficients and multipliers share: still the same combination of the
-- facts, and the constant divides with them because it is that combination's
def FMRow.reduce (r : FMRow) : FMRow :=
  -- most rows hold a one, and share nothing
  if r.coefs.any (fun c => c == 1 || c == -1) || r.mult.any (·.2 == 1) then r else
  let g := r.mult.foldl (fun g (_, m) => Nat.gcd g m) (r.coefs.foldl (fun g c => Nat.gcd g c.natAbs) 0)
  if g ≤ 1 then r else ⟨r.coefs.map (· / (g : Int)), r.const / (g : Int), r.mult.map (fun (i, m) => (i, m / g)), r.width⟩

-- two multiplier lists of one fact list, a fact missing from one read as zero there: a cut made since
-- one was written is a fact it did not use
partial def addMults (ka kb : Nat) : List (Nat × Nat) → List (Nat × Nat) → List (Nat × Nat)
  | [], ys => ys.filterMap fun (j, y) => if kb * y == 0 then none else some (j, kb * y)
  | xs, [] => xs.filterMap fun (i, x) => if ka * x == 0 then none else some (i, ka * x)
  | (i, x) :: xs, (j, y) :: ys =>
    if i < j then (if ka * x == 0 then id else ((i, ka * x) :: ·)) (addMults ka kb xs ((j, y) :: ys))
    else if j < i then (if kb * y == 0 then id else ((j, kb * y) :: ·)) (addMults ka kb ((i, x) :: xs) ys)
    else (if ka * x + kb * y == 0 then id else ((i, ka * x + kb * y) :: ·)) (addMults ka kb xs ys)

-- the multipliers as the dense list they stand for
def FMRow.dense (r : FMRow) : List Nat := Id.run do
  let mut out : Array Nat := Array.replicate r.width 0
  for (i, m) in r.mult do
    if i < out.size then out := out.set! i m
  return out.toList

def unitMult (m i : Nat) : List (Nat × Nat) × Nat := ([(i, 1)], m)

def FMRow.add (a b : FMRow) (ka kb : Nat) : FMRow :=
  FMRow.reduce ⟨Array.zipWith (fun x y => ka * x + kb * y) a.coefs b.coefs, ka * a.const + kb * b.const,
    addMults ka kb a.mult b.mult, max a.width b.width⟩

-- a row whose coefficients share `g > 1` that its constant does not: over integers its sum is a
-- multiple of `g`, so the row divided by `g` with the constant rounded up still holds. the cut
-- that says so, and the row it stands for
def FMRow.tighten (r : FMRow) : Option (LinCombo × Lin) :=
  let g := r.coefs.foldl (fun g c => Nat.gcd g c.natAbs) 0
  if g ≤ 1 || r.const % (g : Int) == 0 then none else
  let up : Int := if r.const ≥ 0 then ((r.const.toNat + g - 1) / g : Nat) else -(((-r.const).toNat / g : Nat) : Int)
  let T : Lin := ⟨r.coefs.toList.map (· / (g : Int)), up⟩
  some (⟨r.dense, g⟩, T)

-- past this many bits a row's numbers only grow, and a certificate holding them is no use to anyone
def k_fmBits : Nat := 1024

def FMRow.huge (r : FMRow) : Bool :=
  r.const.natAbs.log2 > k_fmBits || r.coefs.any (·.natAbs.log2 > k_fmBits) || r.mult.any (·.2.log2 > k_fmBits)

-- how many cuts one refutation may make: each is a fact every later row's multipliers carry
def k_fmCuts : Nat := 8

-- a nonnegative combination of `rows` with every coefficient zero and a constant of at least one,
-- over the facts and the cuts made on the way, which follow them in the order made. a row whose
-- coefficients share a factor its constant does not is cut: rounded, it is a fact of its own. each
-- row it makes is a step of the law's count, as normalizing is: the deadline is no bound to rely on
-- each left side once, with the largest constant: the row that says the most of it
def strongest (rows : List FMRow) : List FMRow :=
  rows.foldl (fun acc r =>
    match acc.findIdx? (fun q => q.coefs == r.coefs) with
    | some j => if r.const > (acc.getD j r).const then acc.set j r else acc
    | none => acc ++ [r]) []

-- `frozen`: a fact no cut may be made from, for a cut that has to hold without it
partial def fourierMotzkinCuts (n : Nat) (facts : Nat) (cuts : List (LinCombo × Lin)) (rows : List FMRow)
    (limit : Nat) (frozen : Option Nat := none) : Option (List Nat × List (LinCombo × Lin)) :=
  match rows.find? (fun r => r.coefs.all (· == 0) && decide (1 ≤ r.const)) with
  | some r => some (r.dense, cuts)
  | none =>
    -- of rows with one left side only the strongest: a cut of a weaker one would say less than it
    let rows := strongest rows
    -- each row that rounds, replaced by the cut's own: one fact, multiplier one
    let (rows, cuts) := rows.foldl (fun (acc : List FMRow × List (LinCombo × Lin)) r =>
      let (out, cuts) := acc
      let free := match frozen with
        | some k => !r.mult.any (·.1 == k)
        | none => true
      match (if cuts.length < k_fmCuts && free then r.tighten else none) with
      | some (combo, T) =>
        let index := facts + cuts.length
        let (m, width) := unitMult (index + 1) index
        (out ++ [⟨rowCoefs n T.coefs, T.const, m, width⟩], cuts ++ [(combo, T)])
      | none => (out ++ [r], cuts)) ([], cuts)
    match rows.find? (fun r => r.coefs.all (· == 0) && decide (1 ≤ r.const)) with
    | some r => some (r.dense, cuts)
    | none =>
    let rows := rows.filter (fun r => !(r.coefs.all (· == 0)))
    let live := (List.range n).filter fun j => rows.any (coefAt ·.coefs j != 0)
    -- a variable some row scales goes last: rows over it alone are what round
    let scaled := fun j => rows.any fun r => (coefAt r.coefs j).natAbs > 1
    let unscaled := live.filter (!scaled ·)
    match (if unscaled.isEmpty then live else unscaled) with
    | [] => none
    | first :: _ =>
      let live := if unscaled.isEmpty then live else unscaled
      -- the variable whose elimination makes fewest rows
      let cost := fun j => (rows.filter (coefAt ·.coefs j > 0)).length * (rows.filter (coefAt ·.coefs j < 0)).length
      let j := live.foldl (fun best j => if cost j < cost best then j else best) first
      let pos := rows.filter (coefAt ·.coefs j > 0)
      let neg := rows.filter (coefAt ·.coefs j < 0)
      let zero := rows.filter (coefAt ·.coefs j == 0)
      -- each pair with the multipliers that cancel `j`, taken from the smallest pair that does
      let next := zero ++ pos.flatMap fun p => neg.map fun q =>
        let a := (coefAt p.coefs j).natAbs
        let b := (coefAt q.coefs j).natAbs
        let g := Nat.gcd a b
        FMRow.add p q (b / g) (a / g)
      if next.length > limit || next.any FMRow.huge || !spendMany next next.length then none
      else fourierMotzkinCuts n facts cuts next limit frozen

-- the same with no cut: a combination of the facts alone, as `derives` reads one
partial def fourierMotzkin (n : Nat) (rows : List FMRow) (limit : Nat) : Option (List Nat) :=
  match rows.find? (fun r => r.coefs.all (· == 0) && decide (1 ≤ r.const)) with
  | some r => some r.dense
  | none =>
    let rows := rows.filter (fun r => !(r.coefs.all (· == 0)))
    let live := (List.range n).filter fun j => rows.any (coefAt ·.coefs j != 0)
    match live with
    | [] => none
    | first :: _ =>
      let cost := fun j => (rows.filter (coefAt ·.coefs j > 0)).length * (rows.filter (coefAt ·.coefs j < 0)).length
      let j := live.foldl (fun best j => if cost j < cost best then j else best) first
      let pos := rows.filter (coefAt ·.coefs j > 0)
      let neg := rows.filter (coefAt ·.coefs j < 0)
      let zero := rows.filter (coefAt ·.coefs j == 0)
      let next := zero ++ pos.flatMap fun p => neg.map fun q =>
        let a := (coefAt p.coefs j).natAbs
        let b := (coefAt q.coefs j).natAbs
        let g := Nat.gcd a b
        FMRow.add p q (b / g) (a / g)
      if next.length > limit || next.any FMRow.huge || !spendMany next next.length then none
      else fourierMotzkin n next limit

-- the variables a fact speaks of, in ascending order
def linVarsOf (L : Lin) : List Nat :=
  let rec go : List Int → Nat → List Nat → List Nat
    | [], _, acc => acc.reverse
    | c :: cs, j, acc => go cs (j + 1) (if c != 0 then j :: acc else acc)
  go L.coefs 0 []

-- `combine` with the facts a zero multiplier leaves out skipped: the same sum, the checks below the
-- same answers as the checker's
def combineSparse (K : List Lin) (ls : List Nat) : Lin :=
  (K.zip ls).foldr (fun (k, l) acc => if l == 0 then acc else (k.scale l).add acc) (Lin.lit 0)

def derivesB (K : List Lin) (lams : List Nat) (mu : Nat) (T : Lin) : Bool :=
  let C := combineSparse K lams
  coefsEq C.coefs (T.scale mu).coefs && decide ((mu : Int) * T.const - mu + 1 ≤ C.const)

def linRefutesB (K : List Lin) (lams : List Nat) : Bool :=
  let C := combineSparse K lams
  coefsEq C.coefs [] && decide (1 ≤ C.const)

def withCutsB : List Lin → List (LinCombo × Lin) → Option (List Lin)
  | K, [] => some K
  | K, (c, T) :: rest => if derivesB K c.lams c.mu T then withCutsB (K ++ [T]) rest else none

def linRefutesByB (K : List Lin) (r : LinRef) : Bool :=
  match withCutsB K r.cuts with
  | some K' => linRefutesB K' r.lams
  | none => false

-- the facts that share a variable with the seed, through one another: the rest cannot help
partial def connected (facts : List Lin) (seen : List Nat) : List Nat :=
  let more := facts.flatMap fun L =>
    let vs := linVarsOf L
    if vs.any seen.contains then vs.filter (!seen.contains ·) else []
  let more := more.eraseDups
  if more.isEmpty then seen else connected facts (seen ++ more)

def k_fmLimit : Nat := 800

-- the facts as rows, those whose variables all lie in `reach` only, each its own multiplier
def rowsOver (facts : List Lin) (reach : List Nat) : Nat × List FMRow :=
  let n := facts.foldl (fun n L => max n L.coefs.length) 0
  let rows := facts.zipIdx.filterMap fun (L, i) =>
    if (linVarsOf L).all reach.contains then
      let (m, width) := unitMult facts.length i
      some ⟨rowCoefs n L.coefs, L.const, m, width⟩
    else none
  (n, rows)

-- the variables the facts nearest the seed's speak of, widening: the seed's own, then one fact away,
-- then everything connected to it. elimination grows with every variable taken in, so a fact one
-- of the narrow windows already shows is shown at a fraction of the cost
def windows (facts : List Lin) (seed : List Nat) : List (List Nat) :=
  let near := (seed ++ facts.flatMap fun L =>
    let vs := linVarsOf L
    if vs.any seed.contains then vs else []).eraseDups
  let all := connected facts seed
  [seed.eraseDups, near, all].foldl (fun acc w =>
    if acc.any (fun v => v.length == w.length) then acc else acc ++ [w]) []

-- cuts round a row's constant once its coefficients share a factor: worth the second elimination
-- only where a fact scales a variable, as a division or a product by a literal does
def scales (facts : List Lin) : Bool := facts.any fun L => L.coefs.any (·.natAbs > 1)

-- `T ≤ 0` from the facts, as `derives` checks it: `T ≥ 1` among them combines to `1 ≤ 0`
def findDerive (K : List Lin) (T : Lin) : Option LinCombo :=
  let negT := (T.scale (-1)).add (Lin.lit 1)
  let all := K ++ [negT]
  (windows all (linVarsOf negT)).findSome? fun reach => do
    let (n, rows) := rowsOver all reach
    let mult ← fourierMotzkin n rows k_fmLimit
    let combo : LinCombo := ⟨mult.take K.length, mult.getD K.length 0⟩
    if derivesB K combo.lams combo.mu T then some combo else none

-- the facts cannot all hold: over rationals where that is enough, else with the cuts integers allow,
-- which only the widest window is searched for
def findRefute (K : List Lin) (seed : List Lin) : Option LinRef :=
  let ws := windows K (seed.flatMap linVarsOf)
  let plain := ws.findSome? fun reach => do
    let (n, rows) := rowsOver K reach
    let mult ← fourierMotzkin n rows k_fmLimit
    if linRefutesB K mult then some ⟨[], mult⟩ else none
  plain <|> do
    if !scales K then none
    let reach ← ws.getLast?
    let (n, rows) := rowsOver K reach
    let (mult, cuts) ← fourierMotzkinCuts n K.length [] rows k_fmLimit
    let r : LinRef := ⟨cuts.map fun (c, T) => (⟨padTo' (K.length + cuts.length) c.lams, c.mu⟩, T), mult⟩
    if linRefutesByB K r then some r else none

def linSideOf (K : List Lin) (w : Nat) (s : Bool) (A : Lin) : Option LinSide := do
  let lo ← findDerive K (Lin.aboveLow s w A)
  let hi ← findDerive K (Lin.belowTop s w A)
  some ⟨lo, hi⟩

-- `T ≤ 0` from the facts and cuts integer rounding gives from them alone, as `withCuts` reads them
def findDeriveCuts (K : List Lin) (T : Lin) : Option (List (LinCombo × Lin) × LinCombo) := do
  if !scales K then none
  let negT := (T.scale (-1)).add (Lin.lit 1)
  let all := K ++ [negT]
  let reach ← (windows all (linVarsOf negT)).getLast?
  let (n, rows) := rowsOver all reach
  let (mult, cuts) ← fourierMotzkinCuts n all.length [] rows k_fmLimit (frozen := some K.length)
  if cuts.isEmpty then none
  -- the negated target's place taken out: no cut was made from it
  let without := fun (ls : List Nat) => ls.take K.length ++ ls.drop (K.length + 1)
  let cuts := cuts.zipIdx.map fun ((c, T'), j) => ((⟨padTo' (K.length + j) (without c.lams), c.mu⟩ : LinCombo), T')
  let K' ← withCutsB K cuts
  let combo : LinCombo := ⟨without mult, mult.getD K.length 0⟩
  if derivesB K' combo.lams combo.mu T then some (cuts, combo) else none

-- one bound, with the cuts it needs where the facts alone do not give it
def boundWithCuts (cuts : Bool) (K : List Lin) (T : Lin) : Option (List (LinCombo × Lin) × LinCombo) :=
  match findDerive K T with
  | some c => some ([], c)
  | none => if cuts then findDeriveCuts K T else none

-- a side shown inside its sort, after the cuts that show it
def linSideCutsOf (cuts : Bool) (K : List Lin) (w : Nat) (s : Bool) (A : Lin) :
    Option (List (LinCombo × Lin) × LinSide) := do
  let (cl, lo) ← boundWithCuts cuts K (Lin.aboveLow s w A)
  let (ch, hi) ← boundWithCuts cuts (K ++ cl.map (·.2)) (Lin.belowTop s w A)
  some (cl ++ ch, ⟨lo, hi⟩)

-- the cuts ahead of the step that needed them
def withCutsAhead (cuts : List (LinCombo × Lin)) (next : LinCert) : LinCert :=
  cuts.foldr (fun (c, T) acc => .cut c T acc) next

-- the goal from the facts of one branch, `added` being what the branch took in beyond the bounds
def linCloseFor (Γ : Ctx) (xs : List Nat) (goal : Term) (K added : List Lin) : Option LinCert :=
  match goal with
  | .bool false => do
    let r ← findRefute K added
    some (.close [] [r])
  | _ => do
    let c ← linCmp Γ xs goal
    let sides := fun (cuts : Bool) => do
      let (ca, sa) ← linSideCutsOf cuts K c.w c.signed c.a
      let (cb, sb) ← linSideCutsOf cuts (K ++ ca.map (·.2)) c.w c.signed c.b
      some (ca ++ cb, sa, sb)
    let (cuts, sa, sb) ← sides false <|> sides true
    let K := K ++ cuts.map (·.2)
    let refutations ← (relFacts c.a c.b c.rel (!c.pos)).mapM fun alt => findRefute (K ++ alt) alt
    some (withCutsAhead cuts (.close [sa, sb] refutations))

-- how many two-way facts one certificate may split on, one inside another
def k_linSplits : Nat := 2

-- every one-way comparison taken in once its sides are shown inside the sort, then the goal; where
-- that fails, a two-way one that shares a variable with the goal or the branch splits it in two
partial def linSearch (Γ : Ctx) (xs : List Nat) (goal : Term) (seed : List Nat) (splits : Nat)
    (K added : List Lin) (pending : List (Nat × Cmp)) : Option LinCert :=
  -- a template whose sides the facts show first, then one whose sides need a cut
  let takeOne := fun (cuts : Bool) => pending.findSome? fun (i, c) =>
    match relFacts c.a c.b c.rel c.pos with
    | [alt] => do
      let (ca, sa) ← linSideCutsOf cuts K c.w c.signed c.a
      let (cb, sb) ← linSideCutsOf cuts (K ++ ca.map (·.2)) c.w c.signed c.b
      some (i, ca ++ cb, sa, sb, alt)
    | _ => none
  match takeOne false <|> takeOne true with
  | some (i, cuts, sa, sb, alt) =>
    let K := K ++ cuts.map (·.2)
    (linSearch Γ xs goal seed splits (K ++ alt) (added ++ alt) (pending.filter (·.1 != i))).map
      fun next => withCutsAhead cuts (.take i sa sb next)
  | none =>
    linCloseFor Γ xs goal K added <|>
    if splits == 0 then none else
    let near := seed ++ added.flatMap linVarsOf
    pending.findSome? fun (i, c) =>
      match relFacts c.a c.b c.rel c.pos with
      | [a1, a2] =>
        if !(linVarsOf (c.a.sub c.b)).any near.contains then none else do
        let sa ← linSideOf K c.w c.signed c.a
        let sb ← linSideOf K c.w c.signed c.b
        let rest := pending.filter (·.1 != i)
        let l ← linSearch Γ xs goal seed (splits - 1) (K ++ a1) (added ++ a1) rest
        let r ← linSearch Γ xs goal seed (splits - 1) (K ++ a2) (added ++ a2) rest
        some (.split i sa sb l r)
      | _ => none

-- the certificate for `goal` from the templates: none where the facts do not reach it
def linCertSearch (Γ : Ctx) (xs : List Nat) (templates : List Term) (goal : Term) : Option LinCert := do
  let K0 ← linBounds Γ xs 0
  -- a template that is `false` contradicts the rest on its own
  let none' : LinSide := ⟨⟨[], 0⟩, ⟨[], 0⟩⟩
  match templates.zipIdx.find? (fun (p, _) => p matches .bool false) with
  | some (_, i) => some (.take i none' none' (.close [] []))
  | none =>
  let pending := templates.zipIdx.filterMap fun (p, i) => (linCmp Γ xs p).map (i, ·)
  -- the sides' own variables, not only their difference's: what shows a side inside its sort speaks
  -- of every variable in it
  let seed := match linCmp Γ xs goal with
    | some c => (linVarsOf c.a ++ linVarsOf c.b).eraseDups
    | none => []
  -- only what shares a variable with the goal, through one another, can take part: each template
  -- taken in costs its sides' two searches. a goal of `false` has no seed, and keeps them all
  let pending := if seed.isEmpty then pending else
    let reach := connected (pending.map fun (_, c) => c.a.sub c.b) seed
    pending.filter fun (_, c) => (linVarsOf (c.a.sub c.b)).all reach.contains
  let cert ← linSearch Γ xs goal seed k_linSplits K0 [] pending
  if linCheck Γ xs templates goal cert then some cert else none

-- what one search has worked out, reached by its own thread alone and dropped with it: a term's by its
-- stored hash. a verdict never depends on what another law asked
structure Memos where
  -- the answers to one question over the same facts, asked again at every node a split leaves them at
  linear : IO.Ref (Std.HashMap UInt64 (Option LinCert))
  -- how many binders a term needs around it for every field it reads to be bound
  needs : IO.Ref (Std.HashMap UInt64 Nat)
  -- whether a term reads no variable
  varless : IO.Ref (Std.HashMap UInt64 Bool)
  -- what a strict evaluation of a term reaches, itself included
  strict : IO.Ref (Std.HashMap UInt64 (Std.HashSet UInt64))
  -- what a closed term evaluates to
  values : IO.Ref (Std.HashMap UInt64 (Option Value))

@[extern "echo_memos_get"]
opaque memosKept : BaseIO (Option Memos)

@[extern "echo_memos_set"]
opaque keepMemos (memos : Memos) : BaseIO Unit

def memos : BaseIO Memos := do
  if let some kept := ← memosKept then return kept
  let made : Memos := {
    linear := ← IO.mkRef {}
    needs := ← IO.mkRef {}
    varless := ← IO.mkRef {}
    strict := ← IO.mkRef {}
    values := ← IO.mkRef {} }
  keepMemos made
  return made

-- `compute`'s value for `key`, from `table` once it has one
@[inline] def remembered {α : Type} (table : Memos → IO.Ref (Std.HashMap UInt64 α)) (key : UInt64) (compute : Unit → α) : BaseIO α := do
  let table := table (← memos)
  let known ← table.modifyGet fun m => (m[key]?, m)
  if let some found := known then return found
  let found := compute ()
  table.modify (·.insert key found)
  return found

@[never_extract] unsafe def memoLinImpl (key : UInt64) (compute : Unit → Option LinCert) : Option LinCert :=
  unsafeBaseIO (remembered (·.linear) key compute)

@[never_extract, implemented_by memoLinImpl]
opaque memoLin (key : UInt64) (compute : Unit → Option LinCert) : Option LinCert

-- the certificate for `goal` from the templates, once per search for one question
def linCertFor (Γ : Ctx) (xs : List Nat) (templates : List Term) (goal : Term) : Option LinCert :=
  let vars := xs.foldl (fun h x => mixHash h (mixHash (hash x) (((Γ x).map Ty.digest).getD 0))) 7
  let key := (goal :: templates).foldl (fun h t => mixHash h t.digest) vars
  memoLin key fun _ => linCertSearch Γ xs templates goal

end EchoKernel.Builder
