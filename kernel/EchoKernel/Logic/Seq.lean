import EchoKernel.Law

/-
the sequence theory. echoc reads a container as a sequence `empty | push(init, last)` and mints the
functions over it with one fixed body each, written out here once more. a program whose functions
have exactly these bodies gets the facts below without a search: each is proven once, against the
bodies, in `SoundSeq.lean`

a shape names the datatype, the element sort, the width of a length and the functions present. a
fact needs some of them and is not there without them
-/

namespace EchoKernel

structure SeqShape where
  d : Nat
  elem : Ty
  w : Nat
  count : Option Nat
  fits : Option Nat
  get : Option Nat
  set : Option Nat
  take : Option Nat
  drop : Option Nat
  cat : Option Nat
  less : Option Nat
  mismatch : Option Nat := none
  grow : Option Nat := none
  deriving Repr, Inhabited

namespace SeqBody

def seqTy (d : Nat) : Ty := .data d
def lenTy (w : Nat) : Ty := .int w false

-- the parts of a push, read by a match of their own wherever the body needs them
def initOf (d x : Nat) : Term := .match (.data d) (.var x (.data d)) [.stop (.data d), .field 0 0 (.data d)]
def lastOf (d x : Nat) (e : Ty) : Term := .match e (.var x (.data d)) [.stop e, .field 0 1 e]

def countBody (d w count s : Nat) : Term :=
  .match (lenTy w) (.var s (.data d))
    [.int (lenTy w) 0, .bin .add (lenTy w) (lenTy w) (.app count (lenTy w) [initOf d s]) (.int (lenTy w) 1)]

-- every count along the way stays below the top of its sort
def fitsBody (d w count fits s : Nat) : Term :=
  .match .bool (.var s (.data d))
    [.bool true, .ite (.app fits .bool [initOf d s])
      (.bin .lt .bool (lenTy w) (.app count (lenTy w) [initOf d s]) (.int (lenTy w) (2 ^ w - 1))) (.bool false)]

def getBody (d w count get : Nat) (e : Ty) (s i : Nat) : Term :=
  .match e (.var s (.data d))
    [.stop e, .ite (.bin .eq .bool (lenTy w) (.var i (lenTy w)) (.app count (lenTy w) [initOf d s]))
      (lastOf d s e) (.app get e [initOf d s, .var i (lenTy w)])]

def setBody (d w count set : Nat) (e : Ty) (s i x : Nat) : Term :=
  .match (.data d) (.var s (.data d))
    [.stop (.data d), .ite (.bin .eq .bool (lenTy w) (.var i (lenTy w)) (.app count (lenTy w) [initOf d s]))
      (.ctor d 1 [initOf d s, .var x e])
      (.ctor d 1 [.app set (.data d) [initOf d s, .var i (lenTy w), .var x e], lastOf d s e])]

def takeBody (d w count take : Nat) (s n : Nat) : Term :=
  .match (.data d) (.var s (.data d))
    [.ctor d 0 [], .ite (.bin .le .bool (lenTy w) (.var n (lenTy w)) (.app count (lenTy w) [initOf d s]))
      (.app take (.data d) [initOf d s, .var n (lenTy w)]) (.var s (.data d))]

def dropBody (d w count drop : Nat) (e : Ty) (s k : Nat) : Term :=
  .match (.data d) (.var s (.data d))
    [.ctor d 0 [], .ite (.bin .le .bool (lenTy w) (.var k (lenTy w)) (.app count (lenTy w) [initOf d s]))
      (.ctor d 1 [.app drop (.data d) [initOf d s, .var k (lenTy w)], lastOf d s e]) (.ctor d 0 [])]

def catBody (d cat : Nat) (e : Ty) (a b : Nat) : Term :=
  .match (.data d) (.var b (.data d))
    [.var a (.data d), .ctor d 1 [.app cat (.data d) [.var a (.data d), initOf d b], lastOf d b e]]

-- `a` before `b` from index `i` on, element by element and then by length: the elements are unsigned
-- integers of width `ew`
def lessBody (d w count get less ew : Nat) (a b i : Nat) : Term :=
  let E := Ty.int ew false
  let ia := Term.var i (lenTy w)
  let ga := Term.app get E [.var a (.data d), ia]
  let gb := Term.app get E [.var b (.data d), ia]
  .ite (.bin .lt .bool (lenTy w) ia (.app count (lenTy w) [.var a (.data d)]))
    (.ite (.bin .lt .bool (lenTy w) ia (.app count (lenTy w) [.var b (.data d)]))
      (.ite (.bin .lt .bool E ga gb) (.bool true)
        (.ite (.bin .eq .bool E ga gb)
          (.app less .bool [.var a (.data d), .var b (.data d), .bin .add (lenTy w) (lenTy w) ia (.int (lenTy w) 1)])
          (.bool false)))
      (.bool false))
    (.bin .lt .bool (lenTy w) ia (.app count (lenTy w) [.var b (.data d)]))

-- the first index from `i` on where `a` and `b` differ, or where the shorter one ends
def mismatchBody (d w count get mm : Nat) (e : Ty) (a b i : Nat) : Term :=
  let ia := Term.var i (lenTy w)
  let ga := Term.app get e [.var a (.data d), ia]
  let gb := Term.app get e [.var b (.data d), ia]
  .ite (.bin .lt .bool (lenTy w) ia (.app count (lenTy w) [.var a (.data d)]))
    (.ite (.bin .lt .bool (lenTy w) ia (.app count (lenTy w) [.var b (.data d)]))
      (.ite (.bin .eq .bool e ga gb)
        (.app mm (lenTy w) [.var a (.data d), .var b (.data d), .bin .add (lenTy w) (lenTy w) ia (.int (lenTy w) 1)])
        ia)
      ia)
    ia

-- one element appended below the top of the sort, else as it was: no run gets there before running out of memory
def growBody (d w count : Nat) (e : Ty) (s x : Nat) : Term :=
  .ite (.bin .lt .bool (lenTy w) (.app count (lenTy w) [.var s (.data d)]) (.int (lenTy w) (2 ^ w - 1)))
    (.ctor d 1 [.var s (.data d), .var x e]) (.var s (.data d))

end SeqBody

namespace SeqShape

open SeqBody

-- the variables of a fact, by position
def sv (sh : SeqShape) (x : Nat) : Term := .var x (.data sh.d)
def nv (sh : SeqShape) (x : Nat) : Term := .var x (lenTy sh.w)
def ev (sh : SeqShape) (x : Nat) : Term := .var x sh.elem

def le (sh : SeqShape) (a b : Term) : Term := .bin .le .bool (lenTy sh.w) a b
def lt (sh : SeqShape) (a b : Term) : Term := .bin .lt .bool (lenTy sh.w) a b
def eqN (sh : SeqShape) (a b : Term) : Term := .bin .eq .bool (lenTy sh.w) a b
def eqS (sh : SeqShape) (a b : Term) : Term := .bin .eq .bool (.data sh.d) a b
def eqE (sh : SeqShape) (a b : Term) : Term := .bin .eq .bool sh.elem a b
def add (sh : SeqShape) (a b : Term) : Term := .bin .add (lenTy sh.w) (lenTy sh.w) a b
def sub (sh : SeqShape) (a b : Term) : Term := .bin .sub (lenTy sh.w) (lenTy sh.w) a b
def top (sh : SeqShape) : Term := .int (lenTy sh.w) (2 ^ sh.w - 1)
def empty (sh : SeqShape) : Term := .ctor sh.d 0 []

def countOf (sh : SeqShape) (count : Nat) (s : Term) : Term := .app count (lenTy sh.w) [s]
def fitsOf (fits : Nat) (s : Term) : Term := .app fits .bool [s]
def getOf (sh : SeqShape) (get : Nat) (s i : Term) : Term := .app get sh.elem [s, i]
def setOf (sh : SeqShape) (set : Nat) (s i x : Term) : Term := .app set (.data sh.d) [s, i, x]
def takeOf (sh : SeqShape) (take : Nat) (s n : Term) : Term := .app take (.data sh.d) [s, n]
def dropOf (sh : SeqShape) (drop : Nat) (s k : Term) : Term := .app drop (.data sh.d) [s, k]
def catOf (sh : SeqShape) (cat : Nat) (a b : Term) : Term := .app cat (.data sh.d) [a, b]
def lessOf (sh : SeqShape) (less : Nat) (a b : Term) : Term := .app less .bool [a, b, .int (lenTy sh.w) 0]
def growOf (sh : SeqShape) (grow : Nat) (s x : Term) : Term := .app grow (.data sh.d) [s, x]
def mismatchOf (sh : SeqShape) (mm : Nat) (a b : Term) : Term := .app mm (lenTy sh.w) [a, b, .int (lenTy sh.w) 0]
def notT (t : Term) : Term := .un .not .bool .bool t
def eqB (a b : Term) : Term := .bin .eq .bool .bool a b
def andT (a b : Term) : Term := .ite a b (.bool false)

-- a term has a value exactly where it equals itself
def definedness (ty : Ty) (t : Term) : Term := .bin .eq .bool ty t t

def law (params : List (Nat × Ty)) (premises : List Term) (claim : Term) : Law := { params, premises, claim }

-- two sequences whose lengths add up without wrapping
def joinable (sh : SeqShape) (count fits : Nat) : List Term :=
  [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1),
    sh.le (sh.countOf count (sh.sv 1)) (sh.sub sh.top (sh.countOf count (sh.sv 0)))]

-- the facts, by number. the first two say where an operation that can fail has a value
def fact (sh : SeqShape) : Nat → Option Law
  -- an element is there below the length
  | 0 => do
    let count ← sh.count; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (definedness sh.elem (sh.getOf get (sh.sv 0) (sh.nv 1))))
  | 1 => do
    let count ← sh.count; let set ← sh.set
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)] [sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (definedness (.data sh.d) (sh.setOf set (sh.sv 0) (sh.nv 1) (sh.ev 2))))
  -- all but the first `k`: that many fewer, itself when `k` is none, nothing when `k` is all of it,
  -- a sequence still, each element `k` further along, and dropping again is dropping the sum
  | 2 => do
    let count ← sh.count; let fits ← sh.fits; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqN (sh.countOf count (sh.dropOf drop (sh.sv 0) (sh.nv 1))) (sh.sub (sh.countOf count (sh.sv 0)) (sh.nv 1))))
  | 3 => do
    let _ ← sh.count; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [sh.eqN (sh.nv 1) (.int (lenTy sh.w) 0)]
      (sh.eqS (sh.dropOf drop (sh.sv 0) (sh.nv 1)) (sh.sv 0)))
  | 4 => do
    let count ← sh.count; let fits ← sh.fits; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.eqN (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.dropOf drop (sh.sv 0) (sh.nv 1)) sh.empty))
  | 5 => do
    let _ ← sh.count; let fits ← sh.fits; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0)] (fitsOf fits (sh.dropOf drop (sh.sv 0) (sh.nv 1))))
  | 6 => do
    let count ← sh.count; let fits ← sh.fits; let drop ← sh.drop; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0)),
        sh.lt (sh.nv 2) (sh.sub (sh.countOf count (sh.sv 0)) (sh.nv 1))]
      (sh.eqE (sh.getOf get (sh.dropOf drop (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.getOf get (sh.sv 0) (sh.add (sh.nv 1) (sh.nv 2)))))
  | 7 => do
    let count ← sh.count; let fits ← sh.fits; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0)),
        sh.le (sh.nv 2) (sh.sub (sh.countOf count (sh.sv 0)) (sh.nv 1))]
      (sh.eqS (sh.dropOf drop (sh.dropOf drop (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.dropOf drop (sh.sv 0) (sh.add (sh.nv 1) (sh.nv 2)))))
  -- the first `n`: that many, all of it when `n` is its length, a sequence still, the same elements
  -- below `n`, taking fewer again is taking fewer, and dropping from it is taking from what is dropped
  | 8 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqN (sh.countOf count (sh.takeOf take (sh.sv 0) (sh.nv 1))) (sh.nv 1)))
  | 9 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.eqN (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.takeOf take (sh.sv 0) (sh.nv 1)) (sh.sv 0)))
  | 10 => do
    let _ ← sh.count; let fits ← sh.fits; let take ← sh.take
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0)] (fitsOf fits (sh.takeOf take (sh.sv 0) (sh.nv 1))))
  | 11 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0)), sh.lt (sh.nv 2) (sh.nv 1)]
      (sh.eqE (sh.getOf get (sh.takeOf take (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.getOf get (sh.sv 0) (sh.nv 2))))
  | 12 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.le (sh.nv 2) (sh.nv 1), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.takeOf take (sh.takeOf take (sh.sv 0) (sh.nv 1)) (sh.nv 2)) (sh.takeOf take (sh.sv 0) (sh.nv 2))))
  | 13 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.le (sh.nv 2) (sh.nv 1), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.dropOf drop (sh.takeOf take (sh.sv 0) (sh.nv 1)) (sh.nv 2))
        (sh.takeOf take (sh.dropOf drop (sh.sv 0) (sh.nv 2)) (sh.sub (sh.nv 1) (sh.nv 2)))))
  -- two runs together: as long as both, a sequence where the sum does not wrap, the first run and
  -- then the second, split at any index equal to the first's count, and so element by element
  | 14 => do
    let count ← sh.count; let cat ← sh.cat
    some (law [(0, .data sh.d), (1, .data sh.d)] []
      (sh.eqN (sh.countOf count (sh.catOf cat (sh.sv 0) (sh.sv 1))) (sh.add (sh.countOf count (sh.sv 0)) (sh.countOf count (sh.sv 1)))))
  | 15 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat
    some (law [(0, .data sh.d), (1, .data sh.d)] (sh.joinable count fits)
      (fitsOf fits (sh.catOf cat (sh.sv 0) (sh.sv 1))))
  | 16 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let take ← sh.take
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.eqN (sh.nv 2) (sh.countOf count (sh.sv 0))])
      (sh.eqS (sh.takeOf take (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.sv 0)))
  | 17 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.eqN (sh.nv 2) (sh.countOf count (sh.sv 0))])
      (sh.eqS (sh.dropOf drop (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.sv 1)))
  | 18 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let get ← sh.get
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.lt (sh.nv 2) (sh.countOf count (sh.sv 0))])
      (sh.eqE (sh.getOf get (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.getOf get (sh.sv 0) (sh.nv 2))))
  | 19 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let get ← sh.get
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.le (sh.countOf count (sh.sv 0)) (sh.nv 2),
        sh.lt (sh.nv 2) (sh.add (sh.countOf count (sh.sv 0)) (sh.countOf count (sh.sv 1)))])
      (sh.eqE (sh.getOf get (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2))
        (sh.getOf get (sh.sv 1) (sh.sub (sh.nv 2) (sh.countOf count (sh.sv 0))))))
  -- the order on sequences of unsigned integers: defined from any index, nothing before itself,
  -- transitive, never both ways, and two are one exactly where neither is before the other
  | 20 => do
    let fits ← sh.fits; let less ← sh.less
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)] [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1)]
      (definedness .bool (.app less .bool [sh.sv 0, sh.sv 1, sh.nv 2])))
  | 21 => do
    let fits ← sh.fits; let less ← sh.less
    some (law [(0, .data sh.d)] [fitsOf fits (sh.sv 0)] (notT (sh.lessOf less (sh.sv 0) (sh.sv 0))))
  | 22 => do
    let fits ← sh.fits; let less ← sh.less
    some (law [(0, .data sh.d), (1, .data sh.d), (2, .data sh.d)]
      [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1), fitsOf fits (sh.sv 2),
        sh.lessOf less (sh.sv 0) (sh.sv 1), sh.lessOf less (sh.sv 1) (sh.sv 2)]
      (sh.lessOf less (sh.sv 0) (sh.sv 2)))
  | 23 => do
    let fits ← sh.fits; let less ← sh.less
    some (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1), sh.lessOf less (sh.sv 0) (sh.sv 1)]
      (notT (sh.lessOf less (sh.sv 1) (sh.sv 0))))
  | 24 => do
    let fits ← sh.fits; let less ← sh.less
    some (law [(0, .data sh.d), (1, .data sh.d)] [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1)]
      (eqB (sh.eqS (sh.sv 0) (sh.sv 1))
        (andT (notT (sh.lessOf less (sh.sv 0) (sh.sv 1))) (notT (sh.lessOf less (sh.sv 1) (sh.sv 0))))))
  -- the first index where two sequences differ: defined, two of one length are one exactly where their
  -- elements agree there, it is within both, and below both the elements there differ
  | 25 => do
    let fits ← sh.fits; let mm ← sh.mismatch
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)] [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1)]
      (definedness (lenTy sh.w) (.app mm (lenTy sh.w) [sh.sv 0, sh.sv 1, sh.nv 2])))
  | 26 => do
    let count ← sh.count; let fits ← sh.fits; let mm ← sh.mismatch; let get ← sh.get
    let m := sh.mismatchOf mm (sh.sv 0) (sh.sv 1)
    some (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1), sh.eqN (sh.countOf count (sh.sv 0)) (sh.countOf count (sh.sv 1))]
      (eqB (sh.eqS (sh.sv 0) (sh.sv 1))
        (.ite (sh.lt m (sh.countOf count (sh.sv 0))) (sh.eqE (sh.getOf get (sh.sv 0) m) (sh.getOf get (sh.sv 1) m))
          (.bool true))))
  | 27 => do
    let count ← sh.count; let fits ← sh.fits; let mm ← sh.mismatch
    some (law [(0, .data sh.d), (1, .data sh.d)] [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1)]
      (andT (sh.le (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf count (sh.sv 0)))
        (sh.le (sh.mismatchOf mm (sh.sv 0) (sh.sv 1)) (sh.countOf count (sh.sv 1)))))
  | 28 => do
    let count ← sh.count; let fits ← sh.fits; let mm ← sh.mismatch; let get ← sh.get
    let m := sh.mismatchOf mm (sh.sv 0) (sh.sv 1)
    some (law [(0, .data sh.d), (1, .data sh.d)]
      [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1), sh.lt m (sh.countOf count (sh.sv 0)),
        sh.lt m (sh.countOf count (sh.sv 1))]
      (notT (sh.eqE (sh.getOf get (sh.sv 0) m) (sh.getOf get (sh.sv 1) m))))
  -- one element replaced: as long as before, and the new element at its index and the old ones elsewhere
  | 29 => do
    let count ← sh.count; let fits ← sh.fits; let set ← sh.set
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)]
      [fitsOf fits (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqN (sh.countOf count (sh.setOf set (sh.sv 0) (sh.nv 1) (sh.ev 2))) (sh.countOf count (sh.sv 0))))
  | 30 => do
    let count ← sh.count; let fits ← sh.fits; let set ← sh.set; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem), (3, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0)), sh.lt (sh.nv 3) (sh.countOf count (sh.sv 0))]
      (sh.eqE (sh.getOf get (sh.setOf set (sh.sv 0) (sh.nv 1) (sh.ev 2)) (sh.nv 3))
        (.ite (sh.eqN (sh.nv 3) (sh.nv 1)) (sh.ev 2) (sh.getOf get (sh.sv 0) (sh.nv 3)))))
  -- joining is associative, empty on either side changes nothing, and what `take` and `drop` split
  -- off one sequence joins back into it
  | 31 => do
    let cat ← sh.cat
    some (law [(0, .data sh.d), (1, .data sh.d), (2, .data sh.d)] []
      (sh.eqS (sh.catOf cat (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.sv 2)) (sh.catOf cat (sh.sv 0) (sh.catOf cat (sh.sv 1) (sh.sv 2)))))
  | 32 => do
    let cat ← sh.cat
    some (law [(0, .data sh.d)] [] (sh.eqS (sh.catOf cat (sh.sv 0) sh.empty) (sh.sv 0)))
  | 33 => do
    let cat ← sh.cat
    some (law [(0, .data sh.d)] [] (sh.eqS (sh.catOf cat sh.empty (sh.sv 0)) (sh.sv 0)))
  | 34 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let take ← sh.take; let drop ← sh.drop
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.le (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.catOf cat (sh.takeOf take (sh.sv 0) (sh.nv 1)) (sh.dropOf drop (sh.sv 0) (sh.nv 1))) (sh.sv 0)))
  -- one element appended: a sequence still, and the push itself below the top
  | 35 => do
    let _ ← sh.count; let fits ← sh.fits; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, sh.elem)] [fitsOf fits (sh.sv 0)] (fitsOf fits (sh.growOf grow (sh.sv 0) (sh.ev 1))))
  | 36 => do
    let count ← sh.count; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, sh.elem)] [sh.lt (sh.countOf count (sh.sv 0)) sh.top]
      (sh.eqS (sh.growOf grow (sh.sv 0) (sh.ev 1)) (.ctor sh.d 1 [sh.sv 0, sh.ev 1])))
  -- two prefixes one longer are one exactly where the shorter ones are and the elements after them agree
  | 37 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let get ← sh.get
    let one := Term.int (lenTy sh.w) 1
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), fitsOf fits (sh.sv 1), sh.lt (sh.nv 2) (sh.countOf count (sh.sv 0)),
        sh.lt (sh.nv 2) (sh.countOf count (sh.sv 1))]
      (eqB (sh.eqS (sh.takeOf take (sh.sv 0) (sh.add (sh.nv 2) one)) (sh.takeOf take (sh.sv 1) (sh.add (sh.nv 2) one)))
        (andT (sh.eqS (sh.takeOf take (sh.sv 0) (sh.nv 2)) (sh.takeOf take (sh.sv 1) (sh.nv 2)))
          (sh.eqE (sh.getOf get (sh.sv 0) (sh.nv 2)) (sh.getOf get (sh.sv 1) (sh.nv 2))))))
  -- none of it is nothing
  | 38 => do
    let _ ← sh.count; let fits ← sh.fits; let take ← sh.take
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.eqN (sh.nv 1) (.int (lenTy sh.w) 0)]
      (sh.eqS (sh.takeOf take (sh.sv 0) (sh.nv 1)) sh.empty))
  -- a prefix and the element after it pushed back on are the prefix one longer
  | 39 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0))]
      (sh.eqS (.ctor sh.d 1 [sh.takeOf take (sh.sv 0) (sh.nv 1), sh.getOf get (sh.sv 0) (sh.nv 1)])
        (sh.takeOf take (sh.sv 0) (sh.add (sh.nv 1) (.int (lenTy sh.w) 1)))))
  -- a sequence is its prefix one shorter and an element exactly when that element is its last
  | 40 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let get ← sh.get
    some (law [(0, .data sh.d), (1, lenTy sh.w), (2, sh.elem)]
      [fitsOf fits (sh.sv 0), sh.lt (sh.nv 1) (sh.countOf count (sh.sv 0)),
        sh.eqN (sh.add (sh.nv 1) (.int (lenTy sh.w) 1)) (sh.countOf count (sh.sv 0))]
      (eqB (sh.eqS (.ctor sh.d 1 [sh.takeOf take (sh.sv 0) (sh.nv 1), sh.ev 2]) (sh.sv 0))
        (sh.eqE (sh.ev 2) (sh.getOf get (sh.sv 0) (sh.nv 1)))))
  -- one element appended leaves what was there: a prefix no longer than before, an element below the
  -- old length, and below the top what is dropped is the dropped part with the element after it
  | 41 => do
    let count ← sh.count; let fits ← sh.fits; let take ← sh.take; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.le (sh.nv 2) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.takeOf take (sh.growOf grow (sh.sv 0) (sh.ev 1)) (sh.nv 2)) (sh.takeOf take (sh.sv 0) (sh.nv 2))))
  | 42 => do
    let count ← sh.count; let fits ← sh.fits; let get ← sh.get; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)] [fitsOf fits (sh.sv 0), sh.lt (sh.nv 2) (sh.countOf count (sh.sv 0))]
      (sh.eqE (sh.getOf get (sh.growOf grow (sh.sv 0) (sh.ev 1)) (sh.nv 2)) (sh.getOf get (sh.sv 0) (sh.nv 2))))
  | 43 => do
    let count ← sh.count; let fits ← sh.fits; let drop ← sh.drop; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, sh.elem), (2, lenTy sh.w)]
      [fitsOf fits (sh.sv 0), sh.lt (sh.countOf count (sh.sv 0)) sh.top, sh.le (sh.nv 2) (sh.countOf count (sh.sv 0))]
      (sh.eqS (sh.dropOf drop (sh.growOf grow (sh.sv 0) (sh.ev 1)) (sh.nv 2)) (.ctor sh.d 1 [sh.dropOf drop (sh.sv 0) (sh.nv 2), sh.ev 1])))
  -- a run joined onto one grown below the top is the two joined, then the element
  | 44 => do
    let count ← sh.count; let cat ← sh.cat; let grow ← sh.grow
    some (law [(0, .data sh.d), (1, .data sh.d), (2, sh.elem)] [sh.lt (sh.countOf count (sh.sv 1)) sh.top]
      (sh.eqS (sh.catOf cat (sh.sv 0) (sh.growOf grow (sh.sv 1) (sh.ev 2))) (.ctor sh.d 1 [sh.catOf cat (sh.sv 0) (sh.sv 1), sh.ev 2])))
  -- a prefix of two runs joined, no longer than the first, is that prefix of the first
  | 45 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let take ← sh.take
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.le (sh.nv 2) (sh.countOf count (sh.sv 0))])
      (sh.eqS (sh.takeOf take (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2)) (sh.takeOf take (sh.sv 0) (sh.nv 2))))
  -- a prefix of two runs joined, at least as long as the first, is the first and a prefix of the second
  | 46 => do
    let count ← sh.count; let fits ← sh.fits; let cat ← sh.cat; let take ← sh.take
    some (law [(0, .data sh.d), (1, .data sh.d), (2, lenTy sh.w)]
      (sh.joinable count fits ++ [sh.le (sh.countOf count (sh.sv 0)) (sh.nv 2)])
      (sh.eqS (sh.takeOf take (sh.catOf cat (sh.sv 0) (sh.sv 1)) (sh.nv 2))
        (sh.catOf cat (sh.sv 0) (sh.takeOf take (sh.sv 1) (sh.sub (sh.nv 2) (sh.countOf count (sh.sv 0)))))))
  | _ => none

def factCount : Nat := 47

-- the function a fact is about, which the search reads it through: the one it says is defined, or
-- the one its claim's left side applies
def guards (sh : SeqShape) (k : Nat) : Option Nat :=
  if k == 0 then sh.get
  else if k == 1 then sh.set
  else if k ≤ 7 then sh.drop
  else if k ≤ 13 then sh.take
  else if k ≤ 19 then sh.cat
  else if k ≤ 24 then sh.less
  else if k ≤ 28 then sh.mismatch
  else if k ≤ 30 then sh.set
  else if k ≤ 34 then sh.cat
  else if k ≤ 36 then sh.grow
  else if k ≤ 41 then sh.take
  else if k == 42 then sh.get
  else if k == 43 then sh.drop
  else if k == 44 then sh.cat
  else sh.take

end SeqShape

end EchoKernel
