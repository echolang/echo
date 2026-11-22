/-
integer operations over a bit pattern of one width, the way codegen emits them: `+ - *` wrap, `/` and
`%` truncate, `>>` is arithmetic on a signed sort. a value is the pattern as a Nat below 2^w
-/

namespace EchoKernel.Bits

def bv (w a : Nat) : BitVec w := BitVec.ofNat w a

def add (w a b : Nat) : Nat := (bv w a + bv w b).toNat
def sub (w a b : Nat) : Nat := (bv w a - bv w b).toNat
def mul (w a b : Nat) : Nat := (bv w a * bv w b).toNat
def neg (w a : Nat) : Nat := (-bv w a).toNat
def bitAnd (w a b : Nat) : Nat := (bv w a &&& bv w b).toNat
def bitOr (w a b : Nat) : Nat := (bv w a ||| bv w b).toNat
def bitXor (w a b : Nat) : Nat := (bv w a ^^^ bv w b).toNat
def bitNot (w a : Nat) : Nat := (~~~bv w a).toNat

-- the lowest signed value, and -1
def lowest (w : Nat) : Nat := 2 ^ (w - 1)
def allOnes (w : Nat) : Nat := 2 ^ w - 1

-- a zero divisor, and the lowest value over -1, stop a debug build and are undefined in a release one
def divDefined (signed : Bool) (w a b : Nat) : Bool :=
  b % 2 ^ w != 0 && !(signed && w > 0 && a % 2 ^ w == lowest w && b % 2 ^ w == allOnes w)

def div (signed : Bool) (w a b : Nat) : Nat :=
  if signed then (BitVec.sdiv (bv w a) (bv w b)).toNat else (bv w a / bv w b).toNat

def rem (signed : Bool) (w a b : Nat) : Nat :=
  if signed then (BitVec.srem (bv w a) (bv w b)).toNat else (bv w a % bv w b).toNat

-- the count shares the value's sort. a negative signed count reads as at least 2^(w-1), so past w
def shiftDefined (w b : Nat) : Bool := b % 2 ^ w < w

def shl (w a b : Nat) : Nat := (bv w a <<< (b % 2 ^ w)).toNat

def shr (signed : Bool) (w a b : Nat) : Nat :=
  if signed then (BitVec.sshiftRight (bv w a) (b % 2 ^ w)).toNat else (bv w a >>> (b % 2 ^ w)).toNat

def lt (signed : Bool) (w a b : Nat) : Bool :=
  if signed then BitVec.slt (bv w a) (bv w b) else BitVec.ult (bv w a) (bv w b)

def le (signed : Bool) (w a b : Nat) : Bool :=
  if signed then BitVec.sle (bv w a) (bv w b) else BitVec.ule (bv w a) (bv w b)

-- extension reads the source's signedness, then the low bits are kept
def cast (signed : Bool) (from_ to : Nat) (a : Nat) : Nat :=
  if signed then ((bv from_ a).signExtend to).toNat else ((bv from_ a).setWidth to).toNat

theorem bv_toNat_lt (w a : Nat) : (bv w a).toNat < 2 ^ w := (bv w a).isLt

end EchoKernel.Bits
