------------------------------- MODULE Queue -------------------------------
(***************************************************************************)
(* The v3 queue (SPECIFICATION.md, "Queue"), one label per access to       *)
(* shared memory. Any process may be killed at any label. A paused process *)
(* needs no action of its own: nothing forces a process to take a step, so *)
(* every pause of every length is among the behaviours checked.            *)
(*                                                                         *)
(* Simplified: turns are unbounded integers (the code wraps at 2^32), and  *)
(* steps are sequentially consistent. genmc/ checks the C memory orders.   *)
(* Copying an element is two steps, so a second writer or an early reader  *)
(* shows as TORN data.                                                     *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS Senders, Receivers,
          Cap,       \* number of slots and nodes
          Pushes,    \* pushes per sender
          Pops,      \* pops per receiver
          Kills,     \* at most this many processes are killed
          Number     \* process -> the number its lock is held under

NIL == -1
TORN == <<"torn", 0>>
NoSlot == [turn |-> 0, node |-> NIL]                \* resting values of local variables
NoNode == [turn |-> 0, state |-> "free", peer |-> NIL]
Procs == Senders \cup Receivers

(* --algorithm Queue
variables
  head = 0, tail = 0,
  slot = [x \in 0..Cap-1 |-> [turn |-> x, node |-> NIL]],
  node = [x \in 0..Cap-1 |-> [turn |-> 0, state |-> "free", peer |-> NIL]],
  data = [x \in 0..Cap-1 |-> TORN],
  dead = {},
  fifo = << >>;     \* what the queue should hold; changes where push and pop take effect

define
  \* The kernel's answer: nobody holds this lock any more.
  Gone(k) == \A p \in Procs : Number[p] = k => p \in dead
  Linked(word, x) == slot[word.turn % Cap] = [turn |-> word.turn + 1, node |-> x]
  Free(turn) == [turn |-> turn, state |-> "free", peer |-> NIL]
end define;

macro advance(counter, from) begin
  if counter = from then counter := from + 1; end if;
end macro;

process Sender \in Senders
variables done = 0, t = 0, s = NoSlot, w = NoNode, n = NIL, i = 0, reclaimed = FALSE;
begin
Push:
  while done < Pushes do
ReadTail:
    t := tail;
ReadBack:
    s := slot[t % Cap];
    if s.turn > t then
HelpTail:
      advance(tail, t);
      goto ReadTail;
    elsif s.turn = t /\ s.node = NIL then
      if n = NIL then i := 0; goto Claim; else goto Mark; end if;
    else
Occupied:
      w := node[s.node];
      if w.state = "queued" /\ w.turn = t - Cap then
        assert Len(fifo) = Cap;                     \* "full" is the truth
GiveUp:
        if n /= NIL then
          assert node[n].peer = Number[self];
          node[n] := Free(node[n].turn);
        end if;
        goto Finished;
      end if;
SettleSlot:
      if slot[t % Cap] = s then slot[t % Cap] := [turn |-> t, node |-> NIL]; end if;
SettleHead:
      advance(head, t - Cap);
      goto ReadTail;
    end if;

Claim:
    while i < Cap do
      w := node[(t + i) % Cap];
      if w.state = "free" then
TakeFree:
        if node[(t + i) % Cap] = w then
          n := (t + i) % Cap;
          node[n] := [turn |-> w.turn, state |-> "held", peer |-> Number[self]];
          goto Write1;
        end if;
      end if;
NextFree:
      i := i + 1;
    end while;
    if reclaimed then goto Finished; end if;        \* no node to be had: "full"
StartReclaim:
    reclaimed := TRUE;
    i := 0;
Reclaim:
    while i < Cap do
      w := node[i];
      if w.state /= "free" /\ w.peer /= Number[self] then
AskKernel:
        if Gone(w.peer) then
LookAgain:                                          \* it may have linked before it died
          if Linked(w, i) then
            if w.state = "queued" then goto NextNode; end if;
ReclaimSlot:
            if Linked(w, i) then slot[w.turn % Cap] := [turn |-> w.turn + Cap, node |-> NIL]; end if;
ReclaimHead:
            advance(head, w.turn);
          end if;
FreeNode:
          if node[i] = w then node[i] := Free(w.turn); end if;
        end if;
      end if;
NextNode:
      i := i + 1;
    end while;
    goto ReadTail;

Write1:
    data[n] := TORN;
Write2:
    data[n] := <<self, done>>;
    goto ReadTail;
Mark:
    assert node[n].peer = Number[self];
    node[n] := [turn |-> t, state |-> "queued", peer |-> Number[self]];
Link:
    if slot[t % Cap] = s then
      slot[t % Cap] := [turn |-> t + 1, node |-> n];
      fifo := Append(fifo, <<self, done>>);          \* push takes effect
    else
      goto ReadTail;
    end if;
MoveTail:
    advance(tail, t);
Finished:
    done := done + 1;
    t := 0; s := NoSlot; w := NoNode; n := NIL; i := 0; reclaimed := FALSE;
  end while;
end process;

process Receiver \in Receivers
variables popped = 0, h = 0, f = NoSlot, v = NoNode, got = NIL, want = TORN;
begin
Pop:
  while popped < Pops do
ReadHead:
    h := head;
ReadFront:
    f := slot[h % Cap];
    if f.turn <= h then
      assert fifo = << >>;                          \* "empty" is the truth
      goto PopDone;
    elsif f.turn > h + 1 \/ f.node = NIL then
HelpHead:
      advance(head, h);
      goto ReadHead;
    end if;
ReadNode:
    v := node[f.node];
    if v.state = "queued" /\ v.turn = h then
TakeQueued:
      if node[f.node] = v then
        node[f.node] := [turn |-> h, state |-> "held", peer |-> Number[self]];
        got := f.node;                              \* pop takes effect
        want := Head(fifo);
        fifo := Tail(fifo);
      end if;
    end if;
ClearSlot:
    if slot[h % Cap] = f then slot[h % Cap] := [turn |-> h + Cap, node |-> NIL]; end if;
MoveHead:
    advance(head, h);
    if got = NIL then goto ReadHead; end if;
Read1:
    assert data[got] = want;
Read2:
    assert data[got] = want;
GiveBack:
    assert node[got].peer = Number[self] /\ node[got].state = "held";
    node[got] := Free(h);
PopDone:
    popped := popped + 1;
    h := 0; f := NoSlot; v := NoNode; got := NIL; want := TORN;
  end while;
end process;
end algorithm; *)
\* BEGIN TRANSLATION
VARIABLES pc, head, tail, slot, node, data, dead, fifo

(* define statement *)
Gone(k) == \A p \in Procs : Number[p] = k => p \in dead
Linked(word, x) == slot[word.turn % Cap] = [turn |-> word.turn + 1, node |-> x]
Free(turn) == [turn |-> turn, state |-> "free", peer |-> NIL]

VARIABLES done, t, s, w, n, i, reclaimed, popped, h, f, v, got, want

vars == << pc, head, tail, slot, node, data, dead, fifo, done, t, s, w, n, i, 
           reclaimed, popped, h, f, v, got, want >>

ProcSet == (Senders) \cup (Receivers)

Init == (* Global variables *)
        /\ head = 0
        /\ tail = 0
        /\ slot = [x \in 0..Cap-1 |-> [turn |-> x, node |-> NIL]]
        /\ node = [x \in 0..Cap-1 |-> [turn |-> 0, state |-> "free", peer |-> NIL]]
        /\ data = [x \in 0..Cap-1 |-> TORN]
        /\ dead = {}
        /\ fifo = << >>
        (* Process Sender *)
        /\ done = [self \in Senders |-> 0]
        /\ t = [self \in Senders |-> 0]
        /\ s = [self \in Senders |-> NoSlot]
        /\ w = [self \in Senders |-> NoNode]
        /\ n = [self \in Senders |-> NIL]
        /\ i = [self \in Senders |-> 0]
        /\ reclaimed = [self \in Senders |-> FALSE]
        (* Process Receiver *)
        /\ popped = [self \in Receivers |-> 0]
        /\ h = [self \in Receivers |-> 0]
        /\ f = [self \in Receivers |-> NoSlot]
        /\ v = [self \in Receivers |-> NoNode]
        /\ got = [self \in Receivers |-> NIL]
        /\ want = [self \in Receivers |-> TORN]
        /\ pc = [self \in ProcSet |-> CASE self \in Senders -> "Push"
                                        [] self \in Receivers -> "Pop"]

Push(self) == /\ pc[self] = "Push"
              /\ IF done[self] < Pushes
                    THEN /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                    ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
              /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, 
                              t, s, w, n, i, reclaimed, popped, h, f, v, got, 
                              want >>

ReadTail(self) == /\ pc[self] = "ReadTail"
                  /\ t' = [t EXCEPT ![self] = tail]
                  /\ pc' = [pc EXCEPT ![self] = "ReadBack"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, s, w, n, i, reclaimed, popped, h, f, v, 
                                  got, want >>

ReadBack(self) == /\ pc[self] = "ReadBack"
                  /\ s' = [s EXCEPT ![self] = slot[t[self] % Cap]]
                  /\ IF s'[self].turn > t[self]
                        THEN /\ pc' = [pc EXCEPT ![self] = "HelpTail"]
                             /\ i' = i
                        ELSE /\ IF s'[self].turn = t[self] /\ s'[self].node = NIL
                                   THEN /\ IF n[self] = NIL
                                              THEN /\ i' = [i EXCEPT ![self] = 0]
                                                   /\ pc' = [pc EXCEPT ![self] = "Claim"]
                                              ELSE /\ pc' = [pc EXCEPT ![self] = "Mark"]
                                                   /\ i' = i
                                   ELSE /\ pc' = [pc EXCEPT ![self] = "Occupied"]
                                        /\ i' = i
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, w, n, reclaimed, popped, h, f, v, 
                                  got, want >>

HelpTail(self) == /\ pc[self] = "HelpTail"
                  /\ IF tail = t[self]
                        THEN /\ tail' = t[self] + 1
                        ELSE /\ TRUE
                             /\ tail' = tail
                  /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                  /\ UNCHANGED << head, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

Occupied(self) == /\ pc[self] = "Occupied"
                  /\ w' = [w EXCEPT ![self] = node[s[self].node]]
                  /\ IF w'[self].state = "queued" /\ w'[self].turn = t[self] - Cap
                        THEN /\ Assert(Len(fifo) = Cap, 
                                       "Failure of assertion at line 67, column 9.")
                             /\ pc' = [pc EXCEPT ![self] = "GiveUp"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "SettleSlot"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, n, i, reclaimed, popped, h, f, v, 
                                  got, want >>

GiveUp(self) == /\ pc[self] = "GiveUp"
                /\ IF n[self] /= NIL
                      THEN /\ Assert(node[n[self]].peer = Number[self], 
                                     "Failure of assertion at line 70, column 11.")
                           /\ node' = [node EXCEPT ![n[self]] = Free(node[n[self]].turn)]
                      ELSE /\ TRUE
                           /\ node' = node
                /\ pc' = [pc EXCEPT ![self] = "Finished"]
                /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, s, 
                                w, n, i, reclaimed, popped, h, f, v, got, want >>

SettleSlot(self) == /\ pc[self] = "SettleSlot"
                    /\ IF slot[t[self] % Cap] = s[self]
                          THEN /\ slot' = [slot EXCEPT ![t[self] % Cap] = [turn |-> t[self], node |-> NIL]]
                          ELSE /\ TRUE
                               /\ slot' = slot
                    /\ pc' = [pc EXCEPT ![self] = "SettleHead"]
                    /\ UNCHANGED << head, tail, node, data, dead, fifo, done, 
                                    t, s, w, n, i, reclaimed, popped, h, f, v, 
                                    got, want >>

SettleHead(self) == /\ pc[self] = "SettleHead"
                    /\ IF head = (t[self] - Cap)
                          THEN /\ head' = (t[self] - Cap) + 1
                          ELSE /\ TRUE
                               /\ head' = head
                    /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                    /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, 
                                    t, s, w, n, i, reclaimed, popped, h, f, v, 
                                    got, want >>

Claim(self) == /\ pc[self] = "Claim"
               /\ IF i[self] < Cap
                     THEN /\ w' = [w EXCEPT ![self] = node[(t[self] + i[self]) % Cap]]
                          /\ IF w'[self].state = "free"
                                THEN /\ pc' = [pc EXCEPT ![self] = "TakeFree"]
                                ELSE /\ pc' = [pc EXCEPT ![self] = "NextFree"]
                     ELSE /\ IF reclaimed[self]
                                THEN /\ pc' = [pc EXCEPT ![self] = "Finished"]
                                ELSE /\ pc' = [pc EXCEPT ![self] = "StartReclaim"]
                          /\ w' = w
               /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, 
                               t, s, n, i, reclaimed, popped, h, f, v, got, 
                               want >>

NextFree(self) == /\ pc[self] = "NextFree"
                  /\ i' = [i EXCEPT ![self] = i[self] + 1]
                  /\ pc' = [pc EXCEPT ![self] = "Claim"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, reclaimed, popped, h, f, v, 
                                  got, want >>

TakeFree(self) == /\ pc[self] = "TakeFree"
                  /\ IF node[(t[self] + i[self]) % Cap] = w[self]
                        THEN /\ n' = [n EXCEPT ![self] = (t[self] + i[self]) % Cap]
                             /\ node' = [node EXCEPT ![n'[self]] = [turn |-> w[self].turn, state |-> "held", peer |-> Number[self]]]
                             /\ pc' = [pc EXCEPT ![self] = "Write1"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "NextFree"]
                             /\ UNCHANGED << node, n >>
                  /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, 
                                  s, w, i, reclaimed, popped, h, f, v, got, 
                                  want >>

StartReclaim(self) == /\ pc[self] = "StartReclaim"
                      /\ reclaimed' = [reclaimed EXCEPT ![self] = TRUE]
                      /\ i' = [i EXCEPT ![self] = 0]
                      /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                      /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                      done, t, s, w, n, popped, h, f, v, got, 
                                      want >>

Reclaim(self) == /\ pc[self] = "Reclaim"
                 /\ IF i[self] < Cap
                       THEN /\ w' = [w EXCEPT ![self] = node[i[self]]]
                            /\ IF w'[self].state /= "free" /\ w'[self].peer /= Number[self]
                                  THEN /\ pc' = [pc EXCEPT ![self] = "AskKernel"]
                                  ELSE /\ pc' = [pc EXCEPT ![self] = "NextNode"]
                       ELSE /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                            /\ w' = w
                 /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                 done, t, s, n, i, reclaimed, popped, h, f, v, 
                                 got, want >>

NextNode(self) == /\ pc[self] = "NextNode"
                  /\ i' = [i EXCEPT ![self] = i[self] + 1]
                  /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, reclaimed, popped, h, f, v, 
                                  got, want >>

AskKernel(self) == /\ pc[self] = "AskKernel"
                   /\ IF Gone(w[self].peer)
                         THEN /\ pc' = [pc EXCEPT ![self] = "LookAgain"]
                         ELSE /\ pc' = [pc EXCEPT ![self] = "NextNode"]
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, w, n, i, reclaimed, popped, h, 
                                   f, v, got, want >>

LookAgain(self) == /\ pc[self] = "LookAgain"
                   /\ IF Linked(w[self], i[self])
                         THEN /\ IF w[self].state = "queued"
                                    THEN /\ pc' = [pc EXCEPT ![self] = "NextNode"]
                                    ELSE /\ pc' = [pc EXCEPT ![self] = "ReclaimSlot"]
                         ELSE /\ pc' = [pc EXCEPT ![self] = "FreeNode"]
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, w, n, i, reclaimed, popped, h, 
                                   f, v, got, want >>

ReclaimSlot(self) == /\ pc[self] = "ReclaimSlot"
                     /\ IF Linked(w[self], i[self])
                           THEN /\ slot' = [slot EXCEPT ![w[self].turn % Cap] = [turn |-> w[self].turn + Cap, node |-> NIL]]
                           ELSE /\ TRUE
                                /\ slot' = slot
                     /\ pc' = [pc EXCEPT ![self] = "ReclaimHead"]
                     /\ UNCHANGED << head, tail, node, data, dead, fifo, done, 
                                     t, s, w, n, i, reclaimed, popped, h, f, v, 
                                     got, want >>

ReclaimHead(self) == /\ pc[self] = "ReclaimHead"
                     /\ IF head = (w[self].turn)
                           THEN /\ head' = (w[self].turn) + 1
                           ELSE /\ TRUE
                                /\ head' = head
                     /\ pc' = [pc EXCEPT ![self] = "FreeNode"]
                     /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, 
                                     t, s, w, n, i, reclaimed, popped, h, f, v, 
                                     got, want >>

FreeNode(self) == /\ pc[self] = "FreeNode"
                  /\ IF node[i[self]] = w[self]
                        THEN /\ node' = [node EXCEPT ![i[self]] = Free(w[self].turn)]
                        ELSE /\ TRUE
                             /\ node' = node
                  /\ pc' = [pc EXCEPT ![self] = "NextNode"]
                  /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

Write1(self) == /\ pc[self] = "Write1"
                /\ data' = [data EXCEPT ![n[self]] = TORN]
                /\ pc' = [pc EXCEPT ![self] = "Write2"]
                /\ UNCHANGED << head, tail, slot, node, dead, fifo, done, t, s, 
                                w, n, i, reclaimed, popped, h, f, v, got, want >>

Write2(self) == /\ pc[self] = "Write2"
                /\ data' = [data EXCEPT ![n[self]] = <<self, done[self]>>]
                /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                /\ UNCHANGED << head, tail, slot, node, dead, fifo, done, t, s, 
                                w, n, i, reclaimed, popped, h, f, v, got, want >>

Mark(self) == /\ pc[self] = "Mark"
              /\ Assert(node[n[self]].peer = Number[self], 
                        "Failure of assertion at line 129, column 5.")
              /\ node' = [node EXCEPT ![n[self]] = [turn |-> t[self], state |-> "queued", peer |-> Number[self]]]
              /\ pc' = [pc EXCEPT ![self] = "Link"]
              /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, s, 
                              w, n, i, reclaimed, popped, h, f, v, got, want >>

Link(self) == /\ pc[self] = "Link"
              /\ IF slot[t[self] % Cap] = s[self]
                    THEN /\ slot' = [slot EXCEPT ![t[self] % Cap] = [turn |-> t[self] + 1, node |-> n[self]]]
                         /\ fifo' = Append(fifo, <<self, done[self]>>)
                         /\ pc' = [pc EXCEPT ![self] = "MoveTail"]
                    ELSE /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                         /\ UNCHANGED << slot, fifo >>
              /\ UNCHANGED << head, tail, node, data, dead, done, t, s, w, n, 
                              i, reclaimed, popped, h, f, v, got, want >>

MoveTail(self) == /\ pc[self] = "MoveTail"
                  /\ IF tail = t[self]
                        THEN /\ tail' = t[self] + 1
                        ELSE /\ TRUE
                             /\ tail' = tail
                  /\ pc' = [pc EXCEPT ![self] = "Finished"]
                  /\ UNCHANGED << head, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

Finished(self) == /\ pc[self] = "Finished"
                  /\ done' = [done EXCEPT ![self] = done[self] + 1]
                  /\ t' = [t EXCEPT ![self] = 0]
                  /\ s' = [s EXCEPT ![self] = NoSlot]
                  /\ w' = [w EXCEPT ![self] = NoNode]
                  /\ n' = [n EXCEPT ![self] = NIL]
                  /\ i' = [i EXCEPT ![self] = 0]
                  /\ reclaimed' = [reclaimed EXCEPT ![self] = FALSE]
                  /\ pc' = [pc EXCEPT ![self] = "Push"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  popped, h, f, v, got, want >>

Sender(self) == Push(self) \/ ReadTail(self) \/ ReadBack(self)
                   \/ HelpTail(self) \/ Occupied(self) \/ GiveUp(self)
                   \/ SettleSlot(self) \/ SettleHead(self) \/ Claim(self)
                   \/ NextFree(self) \/ TakeFree(self)
                   \/ StartReclaim(self) \/ Reclaim(self) \/ NextNode(self)
                   \/ AskKernel(self) \/ LookAgain(self)
                   \/ ReclaimSlot(self) \/ ReclaimHead(self)
                   \/ FreeNode(self) \/ Write1(self) \/ Write2(self)
                   \/ Mark(self) \/ Link(self) \/ MoveTail(self)
                   \/ Finished(self)

Pop(self) == /\ pc[self] = "Pop"
             /\ IF popped[self] < Pops
                   THEN /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                   ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
             /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, t, 
                             s, w, n, i, reclaimed, popped, h, f, v, got, want >>

ReadHead(self) == /\ pc[self] = "ReadHead"
                  /\ h' = [h EXCEPT ![self] = head]
                  /\ pc' = [pc EXCEPT ![self] = "ReadFront"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, i, reclaimed, popped, f, v, 
                                  got, want >>

ReadFront(self) == /\ pc[self] = "ReadFront"
                   /\ f' = [f EXCEPT ![self] = slot[h[self] % Cap]]
                   /\ IF f'[self].turn <= h[self]
                         THEN /\ Assert(fifo = << >>, 
                                        "Failure of assertion at line 156, column 7.")
                              /\ pc' = [pc EXCEPT ![self] = "PopDone"]
                         ELSE /\ IF f'[self].turn > h[self] + 1 \/ f'[self].node = NIL
                                    THEN /\ pc' = [pc EXCEPT ![self] = "HelpHead"]
                                    ELSE /\ pc' = [pc EXCEPT ![self] = "ReadNode"]
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, w, n, i, reclaimed, popped, h, 
                                   v, got, want >>

HelpHead(self) == /\ pc[self] = "HelpHead"
                  /\ IF head = h[self]
                        THEN /\ head' = h[self] + 1
                        ELSE /\ TRUE
                             /\ head' = head
                  /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                  /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

ReadNode(self) == /\ pc[self] = "ReadNode"
                  /\ v' = [v EXCEPT ![self] = node[f[self].node]]
                  /\ IF v'[self].state = "queued" /\ v'[self].turn = h[self]
                        THEN /\ pc' = [pc EXCEPT ![self] = "TakeQueued"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "ClearSlot"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, i, reclaimed, popped, h, f, 
                                  got, want >>

TakeQueued(self) == /\ pc[self] = "TakeQueued"
                    /\ IF node[f[self].node] = v[self]
                          THEN /\ node' = [node EXCEPT ![f[self].node] = [turn |-> h[self], state |-> "held", peer |-> Number[self]]]
                               /\ got' = [got EXCEPT ![self] = f[self].node]
                               /\ want' = [want EXCEPT ![self] = Head(fifo)]
                               /\ fifo' = Tail(fifo)
                          ELSE /\ TRUE
                               /\ UNCHANGED << node, fifo, got, want >>
                    /\ pc' = [pc EXCEPT ![self] = "ClearSlot"]
                    /\ UNCHANGED << head, tail, slot, data, dead, done, t, s, 
                                    w, n, i, reclaimed, popped, h, f, v >>

ClearSlot(self) == /\ pc[self] = "ClearSlot"
                   /\ IF slot[h[self] % Cap] = f[self]
                         THEN /\ slot' = [slot EXCEPT ![h[self] % Cap] = [turn |-> h[self] + Cap, node |-> NIL]]
                         ELSE /\ TRUE
                              /\ slot' = slot
                   /\ pc' = [pc EXCEPT ![self] = "MoveHead"]
                   /\ UNCHANGED << head, tail, node, data, dead, fifo, done, t, 
                                   s, w, n, i, reclaimed, popped, h, f, v, got, 
                                   want >>

MoveHead(self) == /\ pc[self] = "MoveHead"
                  /\ IF head = h[self]
                        THEN /\ head' = h[self] + 1
                        ELSE /\ TRUE
                             /\ head' = head
                  /\ IF got[self] = NIL
                        THEN /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "Read1"]
                  /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

Read1(self) == /\ pc[self] = "Read1"
               /\ Assert(data[got[self]] = want[self], 
                         "Failure of assertion at line 180, column 5.")
               /\ pc' = [pc EXCEPT ![self] = "Read2"]
               /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, 
                               t, s, w, n, i, reclaimed, popped, h, f, v, got, 
                               want >>

Read2(self) == /\ pc[self] = "Read2"
               /\ Assert(data[got[self]] = want[self], 
                         "Failure of assertion at line 182, column 5.")
               /\ pc' = [pc EXCEPT ![self] = "GiveBack"]
               /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, 
                               t, s, w, n, i, reclaimed, popped, h, f, v, got, 
                               want >>

GiveBack(self) == /\ pc[self] = "GiveBack"
                  /\ Assert(node[got[self]].peer = Number[self] /\ node[got[self]].state = "held", 
                            "Failure of assertion at line 184, column 5.")
                  /\ node' = [node EXCEPT ![got[self]] = Free(h[self])]
                  /\ pc' = [pc EXCEPT ![self] = "PopDone"]
                  /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, 
                                  s, w, n, i, reclaimed, popped, h, f, v, got, 
                                  want >>

PopDone(self) == /\ pc[self] = "PopDone"
                 /\ popped' = [popped EXCEPT ![self] = popped[self] + 1]
                 /\ h' = [h EXCEPT ![self] = 0]
                 /\ f' = [f EXCEPT ![self] = NoSlot]
                 /\ v' = [v EXCEPT ![self] = NoNode]
                 /\ got' = [got EXCEPT ![self] = NIL]
                 /\ want' = [want EXCEPT ![self] = TORN]
                 /\ pc' = [pc EXCEPT ![self] = "Pop"]
                 /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                 done, t, s, w, n, i, reclaimed >>

Receiver(self) == Pop(self) \/ ReadHead(self) \/ ReadFront(self)
                     \/ HelpHead(self) \/ ReadNode(self)
                     \/ TakeQueued(self) \/ ClearSlot(self)
                     \/ MoveHead(self) \/ Read1(self) \/ Read2(self)
                     \/ GiveBack(self) \/ PopDone(self)

(* Allow infinite stuttering to prevent deadlock on termination. *)
Terminating == /\ \A self \in ProcSet: pc[self] = "Done"
               /\ UNCHANGED vars

Next == (\E self \in Senders: Sender(self))
           \/ (\E self \in Receivers: Receiver(self))
           \/ Terminating

Spec == Init /\ [][Next]_vars

Termination == <>(\A self \in ProcSet: pc[self] = "Done")

\* END TRANSLATION

Kill(p) == /\ p \notin dead
           /\ pc[p] /= "Done"
           /\ Cardinality(dead) < Kills
           /\ dead' = dead \cup {p}
           /\ pc' = [pc EXCEPT ![p] = "Killed"]
           /\ UNCHANGED <<head, tail, slot, node, data, fifo, done, t, s, w, n, i,
                          reclaimed, popped, h, f, v, got, want>>

SpecWithKills == Init /\ [][Next \/ \E p \in Procs : Kill(p)]_vars

Holds(p, x) == IF p \in Senders THEN n[p] = x /\ pc[p] /= "MoveTail" /\ pc[p] /= "Finished"
                                ELSE got[p] = x /\ pc[p] /= "PopDone"
Alive == Procs \ dead

\* Every node is free, carries a queued message, is in the hands of one live
\* process, or can be reclaimed.
NothingLost == \A x \in 0..Cap-1 :
  \/ node[x].state = "free"
  \/ node[x].state = "queued" /\ Linked(node[x], x)
  \/ \E p \in Alive : Holds(p, x) /\ node[x].peer = Number[p]
  \/ Gone(node[x].peer)
  \/ \E p \in dead : node[x].peer = Number[p]   \* a number shared with a live process
OneOwner == \A p, q \in Alive : p /= q =>
  \A x \in 0..Cap-1 : ~(Holds(p, x) /\ Holds(q, x))
RingIsFifo == Len(fifo) =
  Cardinality({x \in 0..Cap-1 : node[x].state = "queued" /\ Linked(node[x], x)})
CountersClose == head - tail \in -Cap..1

\* Nobody waits: a process that keeps running finishes, whatever the others do.
Step(p) == IF p \in Senders THEN Sender(p) ELSE Receiver(p)
NeverBlocked == \A p \in Procs :
  WF_vars(Step(p)) => <>(pc[p] \in {"Done", "Killed"})

Interchangeable == Permutations(Senders) \cup Permutations(Receivers)
=============================================================================
