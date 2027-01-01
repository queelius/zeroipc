--------------------------------- MODULE MC ---------------------------------
(* Settings for TLC, and faults put into the algorithm to test the checks. *)
EXTENDS Queue

OwnNumber == [p \in Procs |-> p]
\* One sender and one receiver are threads of one process: they share a
\* number, and its lock outlives either one. CHOOSE picks a particular pair,
\* so this setting must not be used with SYMMETRY.
SharedNumber == LET a == CHOOSE p \in Senders : TRUE
                    b == CHOOSE p \in Receivers : TRUE
                IN [p \in Procs |-> IF p = b THEN a ELSE p]

\* Faults. Each replaces one definition of Queue; see run.sh.
AlwaysGone(k) == TRUE                     \* a live process is taken for dead
FirstDeathCounts(k) == \E p \in dead : Number[p] = k    \* one thread's end frees its siblings' nodes
NoHelp == FALSE                           \* a receiver waits for another to clear the slot
NoSecondLook == FALSE                     \* a dead sender's linked message is freed
PlainAhead(a, b) == a - b                 \* turns are compared without wrapping
=============================================================================
