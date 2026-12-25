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

-- the steps the calling search has left: none for any thread but the owner
def stepsLeft : BaseIO Nat := do
  let tid ← IO.getTID
  let st ← stepState.get
  return if st.owner != tid then 0 else st.limit - st.used

@[never_extract] unsafe def spendManyImpl {α : Type} (_ : α) (n : Nat) : Bool :=
  unsafeBaseIO (takeSteps n)

-- `n` steps of work: false once the law's steps are spent. takes the value worked on so no step is shared
@[never_extract, implemented_by spendManyImpl]
opaque spendMany {α : Type} (x : α) (n : Nat) : Bool

-- whether the law's steps are spent, or the calling search was abandoned: once true, true for the rest
-- of the search, so what it says then is that it broke off
@[never_extract] unsafe def stepsSpentImpl {α : Type} (_ : α) : Bool :=
  unsafeBaseIO do
    let tid ← IO.getTID
    let st ← stepState.get
    return st.owner != tid || st.used > st.limit

@[never_extract, implemented_by stepsSpentImpl]
opaque stepsSpent {α : Type} (x : α) : Bool

-- what a search did, for `--stats`: the sequents it visited, the kits it built and the hypotheses
-- they learned. read by nothing the search decides
structure SearchStats where
  nodes : Nat := 0
  kits : Nat := 0
  learned : Nat := 0
  -- the solver's calls, those that refuted what they were asked, those answered by values kept, and the time in them
  solves : Nat := 0
  refuted : Nat := 0
  held : Nat := 0
  solverNanos : Nat := 0
  deriving Inhabited

initialize searchStats : IO.Ref SearchStats ← IO.mkRef {}

@[never_extract] unsafe def noteImpl {α : Type} (_ : α) (nodes kits learned : Nat) : Bool :=
  unsafeBaseIO do
    searchStats.modify fun st =>
      { st with nodes := st.nodes + nodes, kits := st.kits + kits, learned := st.learned + learned }
    return true

-- counts a node, a kit and the hypotheses it learned; always true. takes the value worked on so no
-- note is shared
@[never_extract, implemented_by noteImpl]
opaque noteWork {α : Type} (x : α) (nodes kits learned : Nat) : Bool

-- one solver call, whether it refuted what it was asked or values kept made it hold, and how long it took
def noteSolver (refuted held : Bool) (nanos : Nat) : BaseIO Unit :=
  searchStats.modify fun st => { st with
    solves := st.solves + 1, refuted := st.refuted + (if refuted then 1 else 0), held := st.held + (if held then 1 else 0),
    solverNanos := st.solverNanos + nanos }

-- the steps spent since the last reset, and what `noteWork` counted, which it zeroes
def takeStats : BaseIO (Nat × SearchStats) := do
  let used := (← stepState.get).used
  let st ← searchStats.modifyGet fun st => (st, {})
  return (used, st)

-- native/memo.c: what the search on this thread worked out, forgotten
@[extern "echo_memos_drop"]
opaque dropMemos : BaseIO Unit

-- native/sat.c: the epoch a solver call started in, which stops it once the count changes hands
@[extern "echo_sat_set_epoch"]
opaque setSatEpoch (epoch : UInt64) : BaseIO Unit

-- a fresh count for the next law, owned by the calling thread
def resetSteps (limit : Nat) : IO Unit := do
  dropMemos
  let tid ← IO.getTID
  let epoch ← stepState.modifyGet fun st => (st.epoch + 1, { owner := tid, used := 0, limit, epoch := st.epoch + 1 })
  setSatEpoch epoch.toUInt64

-- the epoch a search about to start may claim the count in
def stepEpoch : BaseIO Nat := do
  return (← stepState.get).epoch

-- the count to the calling search, unless it was taken back since `epoch`
def claimSteps (epoch : Nat) : BaseIO Unit := do
  let tid ← IO.getTID
  stepState.modify fun st => if st.epoch == epoch then { st with owner := tid } else st

-- the count back to the calling thread, once the search it handed it to is done or abandoned: a solver
-- call the abandoned one is still in stops
def reclaimSteps : BaseIO Unit := do
  let tid ← IO.getTID
  let epoch ← stepState.modifyGet fun st => (st.epoch + 1, { st with owner := tid, epoch := st.epoch + 1 })
  setSatEpoch epoch.toUInt64

end EchoKernel.Builder
