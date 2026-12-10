/-
how much work one law's search may do: a count, so the same law gets the same verdict on every machine.
the counter is outside the pure search, as the SAT oracle is
-/

namespace EchoKernel.Builder

-- the thread that may spend, the steps spent and the limit, in one cell so a spend reads and writes it
-- at once. a search abandoned at its deadline runs on in a thread that no longer owns it: it is refused
-- rather than spending the next law's steps. `epoch` moves whenever the count changes hands, so a
-- search that starts late cannot claim a count already given back
structure StepState where
  owner : UInt64 := 0
  used : Nat := 0
  limit : Nat := 0
  epoch : Nat := 0
  deriving Inhabited

initialize stepState : IO.Ref StepState ← IO.mkRef {}

-- `n` steps from the count, by the owning thread only: false once they are spent, or for any other thread
def takeSteps (n : Nat) : BaseIO Bool := do
  let tid ← IO.getTID
  stepState.modifyGet fun st =>
    if st.owner != tid then (false, st) else (st.used + n ≤ st.limit, { st with used := st.used + n })

@[never_extract] unsafe def spendManyImpl {α : Type} (_ : α) (n : Nat) : Bool :=
  unsafeBaseIO (takeSteps n)

-- `n` steps of work: false once the law's steps are spent. takes the value worked on so no step is shared
@[never_extract, implemented_by spendManyImpl]
opaque spendMany {α : Type} (x : α) (n : Nat) : Bool

-- a fresh count for the next law, owned by the calling thread
def resetSteps (limit : Nat) : IO Unit := do
  let tid ← IO.getTID
  stepState.modify fun st => { owner := tid, used := 0, limit, epoch := st.epoch + 1 }

-- the epoch a search about to start may claim the count in
def stepEpoch : BaseIO Nat := do
  return (← stepState.get).epoch

-- the count to the calling search, unless it was taken back since `epoch`
def claimSteps (epoch : Nat) : BaseIO Unit := do
  let tid ← IO.getTID
  stepState.modify fun st => if st.epoch == epoch then { st with owner := tid } else st

-- the count back to the calling thread, once the search it handed it to is done or abandoned
def reclaimSteps : BaseIO Unit := do
  let tid ← IO.getTID
  stepState.modify fun st => { st with owner := tid, epoch := st.epoch + 1 }

end EchoKernel.Builder
