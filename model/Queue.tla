------------------------------- MODULE Queue -------------------------------
(***************************************************************************)
(* The v3 queue (SPECIFICATION.md, "Queue"), one step per access to shared *)
(* memory. Any process may be killed before any step. A paused process     *)
(* needs no action of its own: nothing forces a process to take a step, so *)
(* pauses of every length are among the behaviours checked.                *)
(*                                                                         *)
(* Steps here are sequentially consistent; genmc/ checks the C memory      *)
(* orders. Turns count modulo M. In the code M is 2^32.                    *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS Senders, Receivers,
          Cap,       \* number of slots and nodes; divides M
          M, Start,  \* turns are modulo M, and the first one is Start
          Pushes,    \* pushes per sender, at least 1
          Pops,      \* pops per receiver, at least 1
          Kills,     \* at most this many processes are killed
          Number     \* process -> the number its lock is held under

NIL == -1
Procs == Senders \cup Receivers
NoSlot == [turn |-> 0, node |-> NIL]
Free   == [turn |-> 0, state |-> "free", peer |-> NIL]
Plus(a, b) == (a + b) % M
\* a - b as the code sees it: a signed number in -M/2 .. M/2 - 1
Ahead(a, b) == LET d == (a - b) % M IN IF 2 * d >= M THEN d - M ELSE d
\* MC.tla replaces these, and Ahead and Gone, to put faults in.
Helps == TRUE
LooksAgain == TRUE

(* --algorithm Queue
variables
  head = Start, tail = Start,
  slot = [x \in 0..Cap-1 |->
            [turn |-> (CHOOSE u \in Start..Start+Cap-1 : u % Cap = x) % M, node |-> NIL]],
  node = [x \in 0..Cap-1 |-> Free],
  data = [x \in 0..Cap-1 |-> <<>>],
  dead = {},
  fifo = << >>;     \* what the queue should hold; changes where push and pop take effect

define
  \* The kernel's answer: nobody holds this lock any more.
  Gone(k) == \A p \in Procs : Number[p] = k => p \in dead
  Linked(word, x) == slot[word.turn % Cap] = [turn |-> Plus(word.turn, 1), node |-> x]
end define;

macro advance(counter, from) begin
  if counter = from then counter := Plus(from, 1); end if;
end macro;
macro nextNode() begin
  w := Free; i := 0;
  goto Reclaim;
end macro;
macro sent() begin
  t := 0; s := NoSlot; n := NIL; reclaimed := FALSE;
  done := done + 1;
  if done < Pushes then goto ReadTail; else goto Done; end if;
end macro;
macro received() begin
  h := 0; f := NoSlot; v := Free; got := NIL; want := <<>>;
  popped := popped + 1;
  if popped < Pops then goto ReadHead; else goto Done; end if;
end macro;

process Sender \in Senders
variables done = 0, t = 0, s = NoSlot, w = Free, n = NIL, i = 0, todo = {}, reclaimed = FALSE;
begin
ReadTail:
  t := tail;
ReadBack:
  with seen = slot[t % Cap] do
    if Ahead(seen.turn, t) > 0 then goto HelpTail;
    elsif seen = [turn |-> t, node |-> NIL] then
      if n = NIL then goto Claim; else goto Mark; end if;
    else s := seen; goto Occupied;
    end if;
  end with;
HelpTail:
  advance(tail, t);
  goto ReadTail;
Occupied:
  if node[s.node].state = "queued" /\ node[s.node].turn = Plus(t, -Cap) then
    assert Len(fifo) = Cap;                       \* "full" is the truth
    if n /= NIL then goto GiveUp; else sent(); end if;
  else goto SettleSlot;
  end if;
SettleSlot:
  if slot[t % Cap] = s then slot[t % Cap] := [turn |-> t, node |-> NIL]; end if;
  s := NoSlot;
SettleHead:
  advance(head, Plus(t, -Cap));
  goto ReadTail;
GiveUp:
  assert node[n].peer = Number[self];
  node[n] := Free;
  sent();

\* A sender takes any free node, or overlooks them all; and it examines any
\* nodes of others in any order. So how the code searches does not matter here.
Claim:
  either
    with x \in {y \in 0..Cap-1 : node[y] = Free} do
      node[x] := [turn |-> 0, state |-> "filling", peer |-> Number[self]];
      n := x;
    end with;
    goto Write;
  or
    if reclaimed then sent();                      \* no node to be had: "full"
    else reclaimed := TRUE; todo := 0..Cap-1; goto Reclaim;
    end if;
  end either;

Reclaim:
  either
    with x \in {y \in todo : node[y] /= Free /\ node[y].peer /= Number[self]} do
      i := x; w := node[x]; todo := todo \ {x};
    end with;
  or
    todo := {}; goto ReadTail;
  end either;
AskKernel:
  if ~Gone(w.peer) then nextNode();
  elsif w.state = "queued" then goto LookAgain;
  else goto FreeNode;
  end if;
LookAgain:                                        \* it may have linked before it died
  if LooksAgain /\ Linked(w, i) then nextNode(); else goto FreeNode; end if;
FreeNode:
  if node[i] = w then node[i] := Free; end if;
  nextNode();

Write:
  data[n] := <<self, done>>;
  goto ReadTail;
Mark:
  assert node[n].peer = Number[self];
  node[n] := [turn |-> t, state |-> "queued", peer |-> Number[self]];
Link:
  if slot[t % Cap] = [turn |-> t, node |-> NIL] then
    slot[t % Cap] := [turn |-> Plus(t, 1), node |-> n];
    fifo := Append(fifo, <<self, done>>);          \* push takes effect
    n := NIL;
  else goto ReadTail;
  end if;
MoveTail:
  advance(tail, t);
  sent();
end process;

process Receiver \in Receivers
variables popped = 0, h = 0, f = NoSlot, v = Free, got = NIL, want = <<>>;
begin
ReadHead:
  h := head;
ReadFront:
  with seen = slot[h % Cap] do
    if Ahead(seen.turn, h) <= 0 then
      assert fifo = << >>;                        \* "empty" is the truth
      received();
    elsif seen.node = NIL \/ seen.turn /= Plus(h, 1) then goto HelpHead;
    else f := seen; goto ReadNode;
    end if;
  end with;
HelpHead:
  advance(head, h);
  goto ReadHead;
ReadNode:
  if node[f.node].state = "queued" /\ node[f.node].turn = h then
    v := node[f.node]; goto TakeQueued;
  elsif Helps then goto ClearSlot;
  else goto ReadHead;
  end if;
TakeQueued:
  if node[f.node] = v then
    assert fifo /= << >> /\ data[f.node] = Head(fifo);
    node[f.node] := [turn |-> h, state |-> "taken", peer |-> Number[self]];
    got := f.node;                                \* pop takes effect
    want := Head(fifo);
    fifo := Tail(fifo);
    v := Free;
  else f := NoSlot; v := Free; goto ReadHead;      \* another receiver was faster
  end if;
ClearSlot:
  if slot[h % Cap] = f then slot[h % Cap] := [turn |-> Plus(h, Cap), node |-> NIL]; end if;
  f := NoSlot;
MoveHead:
  advance(head, h);
  if got = NIL then goto ReadHead; end if;
Read:
  assert data[got] = want;
GiveBack:
  assert node[got] = [turn |-> h, state |-> "taken", peer |-> Number[self]];
  node[got] := Free;
  received();
end process;
end algorithm; *)
\* BEGIN TRANSLATION
VARIABLES pc, head, tail, slot, node, data, dead, fifo

(* define statement *)
Gone(k) == \A p \in Procs : Number[p] = k => p \in dead
Linked(word, x) == slot[word.turn % Cap] = [turn |-> Plus(word.turn, 1), node |-> x]

VARIABLES done, t, s, w, n, i, todo, reclaimed, popped, h, f, v, got, want

vars == << pc, head, tail, slot, node, data, dead, fifo, done, t, s, w, n, i, 
           todo, reclaimed, popped, h, f, v, got, want >>

ProcSet == (Senders) \cup (Receivers)

Init == (* Global variables *)
        /\ head = Start
        /\ tail = Start
        /\ slot = [x \in 0..Cap-1 |->
                     [turn |-> (CHOOSE u \in Start..Start+Cap-1 : u % Cap = x) % M, node |-> NIL]]
        /\ node = [x \in 0..Cap-1 |-> Free]
        /\ data = [x \in 0..Cap-1 |-> <<>>]
        /\ dead = {}
        /\ fifo = << >>
        (* Process Sender *)
        /\ done = [self \in Senders |-> 0]
        /\ t = [self \in Senders |-> 0]
        /\ s = [self \in Senders |-> NoSlot]
        /\ w = [self \in Senders |-> Free]
        /\ n = [self \in Senders |-> NIL]
        /\ i = [self \in Senders |-> 0]
        /\ todo = [self \in Senders |-> {}]
        /\ reclaimed = [self \in Senders |-> FALSE]
        (* Process Receiver *)
        /\ popped = [self \in Receivers |-> 0]
        /\ h = [self \in Receivers |-> 0]
        /\ f = [self \in Receivers |-> NoSlot]
        /\ v = [self \in Receivers |-> Free]
        /\ got = [self \in Receivers |-> NIL]
        /\ want = [self \in Receivers |-> <<>>]
        /\ pc = [self \in ProcSet |-> CASE self \in Senders -> "ReadTail"
                                        [] self \in Receivers -> "ReadHead"]

ReadTail(self) == /\ pc[self] = "ReadTail"
                  /\ t' = [t EXCEPT ![self] = tail]
                  /\ pc' = [pc EXCEPT ![self] = "ReadBack"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, s, w, n, i, todo, reclaimed, popped, h, 
                                  f, v, got, want >>

ReadBack(self) == /\ pc[self] = "ReadBack"
                  /\ LET seen == slot[t[self] % Cap] IN
                       IF Ahead(seen.turn, t[self]) > 0
                          THEN /\ pc' = [pc EXCEPT ![self] = "HelpTail"]
                               /\ s' = s
                          ELSE /\ IF seen = [turn |-> t[self], node |-> NIL]
                                     THEN /\ IF n[self] = NIL
                                                THEN /\ pc' = [pc EXCEPT ![self] = "Claim"]
                                                ELSE /\ pc' = [pc EXCEPT ![self] = "Mark"]
                                          /\ s' = s
                                     ELSE /\ s' = [s EXCEPT ![self] = seen]
                                          /\ pc' = [pc EXCEPT ![self] = "Occupied"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, w, n, i, todo, reclaimed, popped, h, 
                                  f, v, got, want >>

HelpTail(self) == /\ pc[self] = "HelpTail"
                  /\ IF tail = t[self]
                        THEN /\ tail' = Plus(t[self], 1)
                        ELSE /\ TRUE
                             /\ tail' = tail
                  /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                  /\ UNCHANGED << head, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, todo, reclaimed, popped, h, f, v, 
                                  got, want >>

Occupied(self) == /\ pc[self] = "Occupied"
                  /\ IF node[s[self].node].state = "queued" /\ node[s[self].node].turn = Plus(t[self], -Cap)
                        THEN /\ Assert(Len(fifo) = Cap, 
                                       "Failure of assertion at line 84, column 5.")
                             /\ IF n[self] /= NIL
                                   THEN /\ pc' = [pc EXCEPT ![self] = "GiveUp"]
                                        /\ UNCHANGED << done, t, s, n, 
                                                        reclaimed >>
                                   ELSE /\ t' = [t EXCEPT ![self] = 0]
                                        /\ s' = [s EXCEPT ![self] = NoSlot]
                                        /\ n' = [n EXCEPT ![self] = NIL]
                                        /\ reclaimed' = [reclaimed EXCEPT ![self] = FALSE]
                                        /\ done' = [done EXCEPT ![self] = done[self] + 1]
                                        /\ IF done'[self] < Pushes
                                              THEN /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                                              ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "SettleSlot"]
                             /\ UNCHANGED << done, t, s, n, reclaimed >>
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, w, 
                                  i, todo, popped, h, f, v, got, want >>

SettleSlot(self) == /\ pc[self] = "SettleSlot"
                    /\ IF slot[t[self] % Cap] = s[self]
                          THEN /\ slot' = [slot EXCEPT ![t[self] % Cap] = [turn |-> t[self], node |-> NIL]]
                          ELSE /\ TRUE
                               /\ slot' = slot
                    /\ s' = [s EXCEPT ![self] = NoSlot]
                    /\ pc' = [pc EXCEPT ![self] = "SettleHead"]
                    /\ UNCHANGED << head, tail, node, data, dead, fifo, done, 
                                    t, w, n, i, todo, reclaimed, popped, h, f, 
                                    v, got, want >>

SettleHead(self) == /\ pc[self] = "SettleHead"
                    /\ IF head = (Plus(t[self], -Cap))
                          THEN /\ head' = Plus((Plus(t[self], -Cap)), 1)
                          ELSE /\ TRUE
                               /\ head' = head
                    /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                    /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, 
                                    t, s, w, n, i, todo, reclaimed, popped, h, 
                                    f, v, got, want >>

GiveUp(self) == /\ pc[self] = "GiveUp"
                /\ Assert(node[n[self]].peer = Number[self], 
                          "Failure of assertion at line 95, column 3.")
                /\ node' = [node EXCEPT ![n[self]] = Free]
                /\ t' = [t EXCEPT ![self] = 0]
                /\ s' = [s EXCEPT ![self] = NoSlot]
                /\ n' = [n EXCEPT ![self] = NIL]
                /\ reclaimed' = [reclaimed EXCEPT ![self] = FALSE]
                /\ done' = [done EXCEPT ![self] = done[self] + 1]
                /\ IF done'[self] < Pushes
                      THEN /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                      ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                /\ UNCHANGED << head, tail, slot, data, dead, fifo, w, i, todo, 
                                popped, h, f, v, got, want >>

Claim(self) == /\ pc[self] = "Claim"
               /\ \/ /\ \E x \in {y \in 0..Cap-1 : node[y] = Free}:
                          /\ node' = [node EXCEPT ![x] = [turn |-> 0, state |-> "filling", peer |-> Number[self]]]
                          /\ n' = [n EXCEPT ![self] = x]
                     /\ pc' = [pc EXCEPT ![self] = "Write"]
                     /\ UNCHANGED <<done, t, s, todo, reclaimed>>
                  \/ /\ IF reclaimed[self]
                           THEN /\ t' = [t EXCEPT ![self] = 0]
                                /\ s' = [s EXCEPT ![self] = NoSlot]
                                /\ n' = [n EXCEPT ![self] = NIL]
                                /\ reclaimed' = [reclaimed EXCEPT ![self] = FALSE]
                                /\ done' = [done EXCEPT ![self] = done[self] + 1]
                                /\ IF done'[self] < Pushes
                                      THEN /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                                      ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                                /\ todo' = todo
                           ELSE /\ reclaimed' = [reclaimed EXCEPT ![self] = TRUE]
                                /\ todo' = [todo EXCEPT ![self] = 0..Cap-1]
                                /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                                /\ UNCHANGED << done, t, s, n >>
                     /\ node' = node
               /\ UNCHANGED << head, tail, slot, data, dead, fifo, w, i, 
                               popped, h, f, v, got, want >>

Reclaim(self) == /\ pc[self] = "Reclaim"
                 /\ \/ /\ \E x \in {y \in todo[self] : node[y] /= Free /\ node[y].peer /= Number[self]}:
                            /\ i' = [i EXCEPT ![self] = x]
                            /\ w' = [w EXCEPT ![self] = node[x]]
                            /\ todo' = [todo EXCEPT ![self] = todo[self] \ {x}]
                       /\ pc' = [pc EXCEPT ![self] = "AskKernel"]
                    \/ /\ todo' = [todo EXCEPT ![self] = {}]
                       /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                       /\ UNCHANGED <<w, i>>
                 /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                 done, t, s, n, reclaimed, popped, h, f, v, 
                                 got, want >>

AskKernel(self) == /\ pc[self] = "AskKernel"
                   /\ IF ~Gone(w[self].peer)
                         THEN /\ w' = [w EXCEPT ![self] = Free]
                              /\ i' = [i EXCEPT ![self] = 0]
                              /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                         ELSE /\ IF w[self].state = "queued"
                                    THEN /\ pc' = [pc EXCEPT ![self] = "LookAgain"]
                                    ELSE /\ pc' = [pc EXCEPT ![self] = "FreeNode"]
                              /\ UNCHANGED << w, i >>
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, n, todo, reclaimed, popped, h, 
                                   f, v, got, want >>

LookAgain(self) == /\ pc[self] = "LookAgain"
                   /\ IF LooksAgain /\ Linked(w[self], i[self])
                         THEN /\ w' = [w EXCEPT ![self] = Free]
                              /\ i' = [i EXCEPT ![self] = 0]
                              /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                         ELSE /\ pc' = [pc EXCEPT ![self] = "FreeNode"]
                              /\ UNCHANGED << w, i >>
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, n, todo, reclaimed, popped, h, 
                                   f, v, got, want >>

FreeNode(self) == /\ pc[self] = "FreeNode"
                  /\ IF node[i[self]] = w[self]
                        THEN /\ node' = [node EXCEPT ![i[self]] = Free]
                        ELSE /\ TRUE
                             /\ node' = node
                  /\ w' = [w EXCEPT ![self] = Free]
                  /\ i' = [i EXCEPT ![self] = 0]
                  /\ pc' = [pc EXCEPT ![self] = "Reclaim"]
                  /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, 
                                  s, n, todo, reclaimed, popped, h, f, v, got, 
                                  want >>

Write(self) == /\ pc[self] = "Write"
               /\ data' = [data EXCEPT ![n[self]] = <<self, done[self]>>]
               /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
               /\ UNCHANGED << head, tail, slot, node, dead, fifo, done, t, s, 
                               w, n, i, todo, reclaimed, popped, h, f, v, got, 
                               want >>

Mark(self) == /\ pc[self] = "Mark"
              /\ Assert(node[n[self]].peer = Number[self], 
                        "Failure of assertion at line 137, column 3.")
              /\ node' = [node EXCEPT ![n[self]] = [turn |-> t[self], state |-> "queued", peer |-> Number[self]]]
              /\ pc' = [pc EXCEPT ![self] = "Link"]
              /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, s, 
                              w, n, i, todo, reclaimed, popped, h, f, v, got, 
                              want >>

Link(self) == /\ pc[self] = "Link"
              /\ IF slot[t[self] % Cap] = [turn |-> t[self], node |-> NIL]
                    THEN /\ slot' = [slot EXCEPT ![t[self] % Cap] = [turn |-> Plus(t[self], 1), node |-> n[self]]]
                         /\ fifo' = Append(fifo, <<self, done[self]>>)
                         /\ n' = [n EXCEPT ![self] = NIL]
                         /\ pc' = [pc EXCEPT ![self] = "MoveTail"]
                    ELSE /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                         /\ UNCHANGED << slot, fifo, n >>
              /\ UNCHANGED << head, tail, node, data, dead, done, t, s, w, i, 
                              todo, reclaimed, popped, h, f, v, got, want >>

MoveTail(self) == /\ pc[self] = "MoveTail"
                  /\ IF tail = t[self]
                        THEN /\ tail' = Plus(t[self], 1)
                        ELSE /\ TRUE
                             /\ tail' = tail
                  /\ t' = [t EXCEPT ![self] = 0]
                  /\ s' = [s EXCEPT ![self] = NoSlot]
                  /\ n' = [n EXCEPT ![self] = NIL]
                  /\ reclaimed' = [reclaimed EXCEPT ![self] = FALSE]
                  /\ done' = [done EXCEPT ![self] = done[self] + 1]
                  /\ IF done'[self] < Pushes
                        THEN /\ pc' = [pc EXCEPT ![self] = "ReadTail"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                  /\ UNCHANGED << head, slot, node, data, dead, fifo, w, i, 
                                  todo, popped, h, f, v, got, want >>

Sender(self) == ReadTail(self) \/ ReadBack(self) \/ HelpTail(self)
                   \/ Occupied(self) \/ SettleSlot(self)
                   \/ SettleHead(self) \/ GiveUp(self) \/ Claim(self)
                   \/ Reclaim(self) \/ AskKernel(self) \/ LookAgain(self)
                   \/ FreeNode(self) \/ Write(self) \/ Mark(self)
                   \/ Link(self) \/ MoveTail(self)

ReadHead(self) == /\ pc[self] = "ReadHead"
                  /\ h' = [h EXCEPT ![self] = head]
                  /\ pc' = [pc EXCEPT ![self] = "ReadFront"]
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, i, todo, reclaimed, popped, 
                                  f, v, got, want >>

ReadFront(self) == /\ pc[self] = "ReadFront"
                   /\ LET seen == slot[h[self] % Cap] IN
                        IF Ahead(seen.turn, h[self]) <= 0
                           THEN /\ Assert(fifo = << >>, 
                                          "Failure of assertion at line 159, column 7.")
                                /\ h' = [h EXCEPT ![self] = 0]
                                /\ f' = [f EXCEPT ![self] = NoSlot]
                                /\ v' = [v EXCEPT ![self] = Free]
                                /\ got' = [got EXCEPT ![self] = NIL]
                                /\ want' = [want EXCEPT ![self] = <<>>]
                                /\ popped' = [popped EXCEPT ![self] = popped[self] + 1]
                                /\ IF popped'[self] < Pops
                                      THEN /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                                      ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                           ELSE /\ IF seen.node = NIL \/ seen.turn /= Plus(h[self], 1)
                                      THEN /\ pc' = [pc EXCEPT ![self] = "HelpHead"]
                                           /\ f' = f
                                      ELSE /\ f' = [f EXCEPT ![self] = seen]
                                           /\ pc' = [pc EXCEPT ![self] = "ReadNode"]
                                /\ UNCHANGED << popped, h, v, got, want >>
                   /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                   done, t, s, w, n, i, todo, reclaimed >>

HelpHead(self) == /\ pc[self] = "HelpHead"
                  /\ IF head = h[self]
                        THEN /\ head' = Plus(h[self], 1)
                        ELSE /\ TRUE
                             /\ head' = head
                  /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                  /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, todo, reclaimed, popped, h, f, v, 
                                  got, want >>

ReadNode(self) == /\ pc[self] = "ReadNode"
                  /\ IF node[f[self].node].state = "queued" /\ node[f[self].node].turn = h[self]
                        THEN /\ v' = [v EXCEPT ![self] = node[f[self].node]]
                             /\ pc' = [pc EXCEPT ![self] = "TakeQueued"]
                        ELSE /\ IF Helps
                                   THEN /\ pc' = [pc EXCEPT ![self] = "ClearSlot"]
                                   ELSE /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                             /\ v' = v
                  /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, 
                                  done, t, s, w, n, i, todo, reclaimed, popped, 
                                  h, f, got, want >>

TakeQueued(self) == /\ pc[self] = "TakeQueued"
                    /\ IF node[f[self].node] = v[self]
                          THEN /\ Assert(fifo /= << >> /\ data[f[self].node] = Head(fifo), 
                                         "Failure of assertion at line 176, column 5.")
                               /\ node' = [node EXCEPT ![f[self].node] = [turn |-> h[self], state |-> "taken", peer |-> Number[self]]]
                               /\ got' = [got EXCEPT ![self] = f[self].node]
                               /\ want' = [want EXCEPT ![self] = Head(fifo)]
                               /\ fifo' = Tail(fifo)
                               /\ v' = [v EXCEPT ![self] = Free]
                               /\ pc' = [pc EXCEPT ![self] = "ClearSlot"]
                               /\ f' = f
                          ELSE /\ f' = [f EXCEPT ![self] = NoSlot]
                               /\ v' = [v EXCEPT ![self] = Free]
                               /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                               /\ UNCHANGED << node, fifo, got, want >>
                    /\ UNCHANGED << head, tail, slot, data, dead, done, t, s, 
                                    w, n, i, todo, reclaimed, popped, h >>

ClearSlot(self) == /\ pc[self] = "ClearSlot"
                   /\ IF slot[h[self] % Cap] = f[self]
                         THEN /\ slot' = [slot EXCEPT ![h[self] % Cap] = [turn |-> Plus(h[self], Cap), node |-> NIL]]
                         ELSE /\ TRUE
                              /\ slot' = slot
                   /\ f' = [f EXCEPT ![self] = NoSlot]
                   /\ pc' = [pc EXCEPT ![self] = "MoveHead"]
                   /\ UNCHANGED << head, tail, node, data, dead, fifo, done, t, 
                                   s, w, n, i, todo, reclaimed, popped, h, v, 
                                   got, want >>

MoveHead(self) == /\ pc[self] = "MoveHead"
                  /\ IF head = h[self]
                        THEN /\ head' = Plus(h[self], 1)
                        ELSE /\ TRUE
                             /\ head' = head
                  /\ IF got[self] = NIL
                        THEN /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "Read"]
                  /\ UNCHANGED << tail, slot, node, data, dead, fifo, done, t, 
                                  s, w, n, i, todo, reclaimed, popped, h, f, v, 
                                  got, want >>

Read(self) == /\ pc[self] = "Read"
              /\ Assert(data[got[self]] = want[self], 
                        "Failure of assertion at line 191, column 3.")
              /\ pc' = [pc EXCEPT ![self] = "GiveBack"]
              /\ UNCHANGED << head, tail, slot, node, data, dead, fifo, done, 
                              t, s, w, n, i, todo, reclaimed, popped, h, f, v, 
                              got, want >>

GiveBack(self) == /\ pc[self] = "GiveBack"
                  /\ Assert(node[got[self]] = [turn |-> h[self], state |-> "taken", peer |-> Number[self]], 
                            "Failure of assertion at line 193, column 3.")
                  /\ node' = [node EXCEPT ![got[self]] = Free]
                  /\ h' = [h EXCEPT ![self] = 0]
                  /\ f' = [f EXCEPT ![self] = NoSlot]
                  /\ v' = [v EXCEPT ![self] = Free]
                  /\ got' = [got EXCEPT ![self] = NIL]
                  /\ want' = [want EXCEPT ![self] = <<>>]
                  /\ popped' = [popped EXCEPT ![self] = popped[self] + 1]
                  /\ IF popped'[self] < Pops
                        THEN /\ pc' = [pc EXCEPT ![self] = "ReadHead"]
                        ELSE /\ pc' = [pc EXCEPT ![self] = "Done"]
                  /\ UNCHANGED << head, tail, slot, data, dead, fifo, done, t, 
                                  s, w, n, i, todo, reclaimed >>

Receiver(self) == ReadHead(self) \/ ReadFront(self) \/ HelpHead(self)
                     \/ ReadNode(self) \/ TakeQueued(self)
                     \/ ClearSlot(self) \/ MoveHead(self) \/ Read(self)
                     \/ GiveBack(self)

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
                          todo, reclaimed, popped, h, f, v, got, want>>

SpecWithKills == Init /\ [][Next \/ \E p \in Procs : Kill(p)]_vars

Alive == Procs \ dead
Holds(p, x) == IF p \in Senders THEN n[p] = x ELSE got[p] = x

\* Every node is free, carries a queued message, is in the hands of a live
\* process, or can be reclaimed once the last process with its number is gone.
NothingLost == \A x \in 0..Cap-1 :
  \/ node[x] = Free
  \/ node[x].state = "queued" /\ Linked(node[x], x)
  \/ \E p \in Alive : Holds(p, x) /\ node[x].peer = Number[p]
  \/ \E p \in dead : node[x].peer = Number[p]
OneOwner == \A p, q \in Alive : p /= q =>
  \A x \in 0..Cap-1 : ~(Holds(p, x) /\ Holds(q, x))
\* A node in a live process's hands carries no queued message and is not free,
\* so nobody else reads or writes its data.
HandsOff == \A p \in Alive : \A x \in 0..Cap-1 : Holds(p, x) =>
  node[x] /= Free /\ node[x].peer = Number[p] /\ ~(node[x].state = "queued" /\ Linked(node[x], x))
RingIsFifo == Len(fifo) =
  Cardinality({x \in 0..Cap-1 : node[x].state = "queued" /\ Linked(node[x], x)})
\* Each counter is at most one behind.
CountersClose == Ahead(tail, head) - Len(fifo) \in -1..1

\* Nobody waits: a process that keeps running finishes, whatever the others do.
Step(p) == IF p \in Senders THEN Sender(p) ELSE Receiver(p)
NeverBlocked == \A p \in Procs :
  WF_vars(Step(p)) => <>(pc[p] \in {"Done", "Killed"})

\* Must be violated: it says some of the work is never done.
WorkLeft == \/ \E p \in Senders : done[p] < Pushes
            \/ \E p \in Receivers : popped[p] < Pops

Interchangeable == Permutations(Senders) \cup Permutations(Receivers)
=============================================================================
