--------------------------------- MODULE MC ---------------------------------
EXTENDS Queue
OwnNumber == [p \in Procs |-> p]
\* One sender and one receiver are threads of one process, or a fork that kept
\* its parent's Memory: they share a number, and its lock outlives either one.
SharedNumber == LET a == CHOOSE p \in Senders : TRUE
                    b == CHOOSE p \in Receivers : TRUE
                IN [p \in Procs |-> IF p = b THEN a ELSE p]
=============================================================================
