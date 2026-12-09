---------------------------- MODULE ProjectLock ----------------------------
(* The project lock of tmt_run_analyze (take_tree_lock / release_tree_lock in src/c/campaign.c).

   A run opens (creating if missing) the lock path, takes flock on what it opened without waiting,
   then checks that the path still names the file it holds; if not, it lets go and starts over.
   At the end it removes the path while still holding the lock, then lets go.

   The file is removed so that lock files do not pile up in /tmp (one per project path ever
   analyzed). Removal alone would let a run that opened the old file before the removal and one
   that created the new file both hold "the" lock; the check after flock closes that gap.

   CheckPath = FALSE models the protocol without the check: TLC finds two runs in the critical
   section at once. *)
EXTENDS Naturals, FiniteSets

CONSTANTS Runs, MaxInodes, CheckPath

VARIABLES
  path,     \* the inode the lock path names, 0 when there is no file
  next,     \* the next inode a create makes
  holder,   \* holder[i]: the run holding flock on inode i, or "none"
  pc,       \* where each run is
  mine      \* the inode each run opened

vars == <<path, next, holder, pc, mine>>

Inodes == 1..MaxInodes
States == {"idle", "opened", "locked", "cs", "done", "busy"}

TypeOK ==
  /\ path \in 0..MaxInodes
  /\ next \in 1..(MaxInodes + 1)
  /\ holder \in [Inodes -> Runs \cup {"none"}]
  /\ pc \in [Runs -> States]
  /\ mine \in [Runs -> 0..MaxInodes]

Init ==
  /\ path = 0
  /\ next = 1
  /\ holder = [i \in Inodes |-> "none"]
  /\ pc = [r \in Runs |-> "idle"]
  /\ mine = [r \in Runs |-> 0]

\* open(path, O_CREAT): the existing file, or a new one
Open(r) ==
  /\ pc[r] = "idle"
  /\ \/ /\ path # 0
        /\ mine' = [mine EXCEPT ![r] = path]
        /\ UNCHANGED <<path, next>>
     \/ /\ path = 0
        /\ next <= MaxInodes
        /\ path' = next
        /\ next' = next + 1
        /\ mine' = [mine EXCEPT ![r] = next]
  /\ pc' = [pc EXCEPT ![r] = "opened"]
  /\ UNCHANGED holder

\* flock(LOCK_EX | LOCK_NB): taken, or the run stops ("another analyze is running")
Lock(r) ==
  /\ pc[r] = "opened"
  /\ IF holder[mine[r]] = "none"
       THEN /\ holder' = [holder EXCEPT ![mine[r]] = r]
            /\ pc' = [pc EXCEPT ![r] = "locked"]
       ELSE /\ pc' = [pc EXCEPT ![r] = "busy"]
            /\ UNCHANGED holder
  /\ UNCHANGED <<path, next, mine>>

\* stat(path) against fstat(fd): the same file, or let go and open again
Check(r) ==
  /\ pc[r] = "locked"
  /\ IF ~CheckPath \/ path = mine[r]
       THEN /\ pc' = [pc EXCEPT ![r] = "cs"]
            /\ UNCHANGED holder
       ELSE /\ holder' = [holder EXCEPT ![mine[r]] = "none"]
            /\ pc' = [pc EXCEPT ![r] = "idle"]
  /\ UNCHANGED <<path, next, mine>>

\* release_tree_lock: unlink while holding (only if the path still names it), then close
Release(r) ==
  /\ pc[r] = "cs"
  /\ path' = IF path = mine[r] THEN 0 ELSE path
  /\ holder' = [holder EXCEPT ![mine[r]] = "none"]
  /\ pc' = [pc EXCEPT ![r] = "done"]
  /\ UNCHANGED <<next, mine>>

Next == \E r \in Runs : Open(r) \/ Lock(r) \/ Check(r) \/ Release(r)

Spec == Init /\ [][Next]_vars

\* Never two runs in the project at once
MutualExclusion == Cardinality({r \in Runs : pc[r] = "cs"}) <= 1

\* A run in the project holds the file the path names: a third run would meet it
HolderOwnsPath == \A r \in Runs : pc[r] = "cs" => (path = mine[r] /\ holder[mine[r]] = r)

=============================================================================
