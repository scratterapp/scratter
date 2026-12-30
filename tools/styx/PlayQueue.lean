module

public import Styx.Spec
meta import Styx.Deriving
meta import Styx.Range
meta import Styx.RangeCmd

@[expose] public section

/-!
What the play queue does, taken from "The play queue", "Editing the queue" and "Shuffle" in
docs/SPECIFICATION.md 3.2.1, the player page's section of docs/PLAYER.md, and the tests where those
two leave something open. Where none of them says, it's what the daemon does today, with the issue
that asks whether it should.

Every item gets a number of its own, so the same song queued twice can be told apart. An order is
then just a list of items, and "what plays keeps playing" means the current item is the same one.
-/

namespace PlayQueue

open Styx

/-- `kMaxQueueItems`: what fits in one 64 KiB payload. -/
def maxItems : Nat := 4095

/-- `kNoQueueIndex`. -/
def noIndex : UInt32 := 0xFFFFFFFF

/-- Previous restarts the song from here on, in ms. -/
def restartAfter : Nat := 3000

/-- A shuffle that leaves this many songs as they were isn't luck. -/
def surelyMoves : Nat := 16

inductive Song where
  | a | b | c
  deriving Repr, DecidableEq, WireCodec

/-- The catalog id. 0 is none. -/
def Song.id : Song → UInt8
  | .a => 1 | .b => 2 | .c => 3

structure Songs where
  list : List Song
  deriving Repr, DecidableEq, WireCodec

attribute [cpp_range(1, 5)] Songs.list

structure Item where
  number : UInt32
  song : Song
  deriving Repr, DecidableEq, WireCodec

instance : Inhabited Item := ⟨{ number := 0, song := .a }⟩

inductive Repeat where
  | off | all | one
  deriving Repr, DecidableEq, WireCodec

inductive Play where
  | stopped | playing | paused
  deriving Repr, DecidableEq, WireCodec

inductive Status where
  | ok | badRequest | notSupported | failed
  deriving Repr, DecidableEq, WireCodec

/-- A place in the queue as it is, so that both ends and one past the end come up often. -/
inductive Place where
  | front (n : UInt8)
  | current
  | back (n : UInt8)
  | past (n : UInt8)
  deriving Repr, DecidableEq, WireCodec

cpp_range Place.front n (0, 6)
cpp_range Place.back n (0, 2)
cpp_range Place.past n (0, 1)
cpp_weight Place.front 4
cpp_weight Place.current 3
cpp_weight Place.back 2

inductive Edit where
  | remove (place : Place)
  | jump (place : Place)
  | move (source : Place) (target : Place)
  deriving Repr, DecidableEq, WireCodec

inductive Op where
  | next
  | previous
  | play
  | pause
  | stop
  | load (song : Song)
  | append (songs : Songs)
  | playNext (songs : Songs)
  | replace (songs : Songs) (current : UInt8)
  | edit (e : Edit)
  /-- An edit that names the revision before this one. -/
  | staleEdit (e : Edit)
  /-- Clear (#677): only the current item stays. -/
  | keepCurrent
  | setShuffle (on : Bool)
  | setRepeat (mode : Repeat)
  /-- The page says the song ended. It only says so of one that plays. -/
  | ended
  /-- The song plays for this long. -/
  | elapse (ms : UInt16)
  /-- From now on the browser a song needs starts, or doesn't. -/
  | browser (works : Bool)
  /-- A switch or seek on its way gets done. -/
  | settle
  /-- Appends until only `room` more fit. -/
  | fill (room : UInt8)
  deriving Repr, DecidableEq, WireCodec

cpp_range Op.replace current (0, 4)
cpp_range Op.elapse ms (1, 4000)
cpp_favor Op.elapse ms [3000, 3001]
cpp_range Op.fill room (0, 6)
cpp_weight Op.next 6
cpp_weight Op.previous 6
cpp_weight Op.play 3
cpp_weight Op.pause 2
cpp_weight Op.stop 2
cpp_weight Op.append 5
cpp_weight Op.playNext 5
cpp_weight Op.replace 4
cpp_weight Op.edit 24
cpp_weight Op.staleEdit 2
cpp_weight Op.keepCurrent 2
cpp_weight Op.setShuffle 6
cpp_weight Op.setRepeat 4
cpp_weight Op.ended 6
cpp_weight Op.elapse 4
cpp_weight Op.browser 2
cpp_weight Op.settle 3

structure Config where
  /-- False holds each switch until `settle`, so commands meet one on its way. -/
  settlesAtOnce : Bool
  deriving Repr, DecidableEq, WireCodec

/-- What nobody can tell in advance: the order a shuffle picked, and the revision after it. -/
structure Picked where
  order : List Item
  revision : UInt32
  deriving Repr, DecidableEq, WireCodec

instance : Inhabited Picked := ⟨{ order := [], revision := 0 }⟩

/-- The song in the player, as opposed to the queue's idea of it. -/
structure Track where
  song : UInt8
  index : UInt32
  /-- None while stopped. -/
  position : Option UInt32
  /-- While playing: what the page was last asked for, and told comes next. -/
  pageSong : Option UInt8
  pageNext : Option UInt8
  deriving Repr, DecidableEq, WireCodec

structure Observable where
  status : Status
  play : Play
  index : UInt32
  revision : UInt32
  shuffle : Bool
  repeatMode : Repeat
  nextSong : UInt8
  items : List Item
  /-- None while a switch may be on its way. -/
  track : Option Track
  deriving Repr, DecidableEq, WireCodec

/-! ## The two orders -/

structure Queue where
  /-- The order it plays in, which is what clients see. -/
  order : List Item
  /-- The same as `order` with shuffle off. -/
  original : List Item
  current : Nat

def Queue.empty : Queue := { order := [], original := [], current := 0 }

def Queue.size (q : Queue) : Nat := q.order.length

def itemAt (list : List Item) (index : Nat) : Item := list.getD index default

def Queue.item (q : Queue) : Item := itemAt q.order q.current

/-- The place of the item that plays in a new order. -/
def follow (item : Item) (order : List Item) : Nat := min (order.idxOf item) (order.length - 1)

def Queue.goTo (q : Queue) (index : Nat) : Queue := { q with current := min index (q.size - 1) }

def insertAt (index : Nat) (new list : List Item) : List Item :=
  list.take index ++ (new ++ list.drop index)

def Queue.append (q : Queue) (new : List Item) : Queue :=
  if q.size + new.length ≤ maxItems then
    { order := q.order ++ new, original := q.original ++ new
      current := if q.size = 0 then 0 else q.current }
  else q

/-- "Play next puts them right after the current item in both." -/
def Queue.playNext (q : Queue) (new : List Item) : Queue :=
  if q.size = 0 then q.append new
  else if q.size + new.length ≤ maxItems then
    { order := insertAt (q.order.idxOf q.item + 1) new q.order
      original := insertAt (q.original.idxOf q.item + 1) new q.original
      current := q.current }
  else q

/-- "A removed item leaves both orders." When it's the current one, the one after it plays, or the
new last one. -/
def Queue.remove (q : Queue) (index : Nat) : Queue :=
  let gone := itemAt q.order index
  let order := q.order.erase gone
  { order := order
    original := q.original.erase gone
    current := if index = q.current then min index (order.length - 1) else follow q.item order }

/-- "Takes every item out of the queue except the one playing." -/
def Queue.keepCurrent (q : Queue) : Queue :=
  { order := [q.item], original := [q.item], current := 0 }

/-- "A move only changes the shuffled one." -/
def Queue.move (q : Queue) (shuffle : Bool) (source target : Nat) : Queue :=
  if source < q.size then
    let moved := itemAt q.order source
    let order := insertAt target [moved] (q.order.erase moved)
    { order := order
      original := if shuffle then q.original else order
      current := follow q.item order }
  else q

/-- Whether `picked` is `first` as it was, then `rest` in some order. -/
def isShuffleOf (first rest picked : List Item) : Bool :=
  picked.take first.length == first && (picked.drop first.length).isPerm rest &&
    (rest.length < surelyMoves || picked.drop first.length != rest)

def shuffled (first rest picked : List Item) : List Item :=
  if isShuffleOf first rest picked then picked else first ++ rest

/-- "Keeps the current item where it is and shuffles what comes after it." -/
def Queue.shuffleOn (q : Queue) (picked : List Item) : Queue :=
  { order := shuffled (q.order.take (q.current + 1)) (q.order.drop (q.current + 1)) picked
    original := q.order
    current := q.current }

/-- "Goes back to the original order, from the current item." -/
def Queue.shuffleOff (q : Queue) : Queue :=
  { order := q.original, original := q.original, current := follow q.item q.original }

/-- With shuffle on, "plays the chosen item first, then the rest shuffled". -/
def Queue.replace (new : List Item) (chosen : Nat) (shuffle : Bool) (picked : List Item) : Queue :=
  if new.length ≤ maxItems then
    if shuffle && chosen < new.length then
      let first := itemAt new chosen
      { order := shuffled [first] (new.erase first) picked, original := new, current := 0 }
    else { order := new, original := new, current := min chosen (new.length - 1) }
  else .empty

/-! ## What plays -/

structure State where
  settlesAtOnce : Bool
  queue : Queue
  revision : UInt32
  /-- The number the next item gets. -/
  nextNumber : UInt32
  shuffle : Bool
  repeatMode : Repeat
  play : Play
  /-- While stopped: nobody asked for it, so "whatever loads next plays". -/
  byItself : Bool
  /-- The page has no song, so Play asks for it again. -/
  reload : Bool
  /-- The song was only just asked for, so its length isn't known. -/
  noLength : Bool
  position : Nat
  browserWorks : Bool
  status : Status
  settled : Bool

def init (c : Config) : Except Unit State := .ok
  { settlesAtOnce := c.settlesAtOnce, queue := .empty, revision := 0, nextNumber := 1,
    shuffle := false, repeatMode := .off, play := .stopped, byItself := true, reload := false,
    noLength := false, position := 0, browserWorks := true, status := .ok, settled := c.settlesAtOnce }

namespace State

def refuse (s : State) (status : Status) : State := { s with status := status }

/-- Starts what `queue` has current, "in the play state it had". -/
def start (s : State) (queue : Queue) : State :=
  { s with queue := queue, position := 0, reload := false, noLength := !s.settled
           play := if s.play = .stopped ∧ s.byItself then .playing else s.play }

/-- If the browser won't start, the answer is Failed and nothing changes. -/
def goTo (s : State) (index : Nat) : State :=
  if s.browserWorks then s.start (s.queue.goTo index) else s.refuse .failed

/-- A stop nobody asked for, or with nothing left to play. -/
def stopByItself (s : State) : State :=
  { s with play := .stopped, byItself := true, reload := true, position := 0 }

def next (s : State) : State :=
  if s.queue.size = 0 then s.refuse .failed
  else if s.queue.current + 1 < s.queue.size then s.goTo (s.queue.current + 1)
  else if s.repeatMode ≠ .off then s.goTo 0
  else if s.play = .stopped then s
  else { s with play := .stopped, byItself := false }

def previousTarget (s : State) : Nat :=
  if s.play ≠ .stopped ∧ s.position > restartAfter then s.queue.current
  else if s.queue.current = 0 then if s.repeatMode = .all then s.queue.size - 1 else 0
  else s.queue.current - 1

def previous (s : State) : State :=
  if s.queue.size = 0 then s.refuse .failed
  -- A restart is a jump inside the song, but the browser still has to work.
  else if s.previousTarget = s.queue.current ∧ s.play ≠ .stopped ∧ ¬ s.noLength ∧ ¬ s.reload then
    if s.browserWorks then { s with position := 0 } else s.refuse .failed
  else s.goTo s.previousTarget

def ended (s : State) : State :=
  if s.play ≠ .playing then s
  else if ¬ s.browserWorks then s.stopByItself
  else if s.repeatMode = .one then s.goTo s.queue.current
  else if s.queue.current + 1 < s.queue.size then s.goTo (s.queue.current + 1)
  else if s.repeatMode = .all then s.goTo 0
  else s.stopByItself

/-- Play, Pause and Stop. With nothing loaded, it stays stopped. -/
def setPlay (s : State) (play : Play) : State :=
  if s.queue.size = 0 then s
  else if play = s.play then s
  else if play = .stopped then { s with play := .stopped, byItself := false }
  else { s with play := play, reload := s.reload && play ≠ .playing
                noLength := s.noLength || (s.reload && play = .playing && !s.settled)
                position := if s.play = .stopped then 0 else s.position }

def number (s : State) (songs : List Song) : List Item :=
  (songs.zipIdx).map fun (song, i) => { number := s.nextNumber + UInt32.ofNat i, song := song }

def numbered (s : State) (count : Nat) : State := { s with nextNumber := s.nextNumber + UInt32.ofNat count }

def replace (s : State) (new : List Item) (chosen : Nat) (picked : List Item) : State :=
  if s.browserWorks then
    { s with revision := s.revision + 1 }.start (.replace new chosen s.shuffle picked)
  else s.refuse .failed

/-- Append and play next. An empty queue "switches to item 0". -/
def add (s : State) (new : List Item) (grown : Queue) : State :=
  if s.queue.size + new.length > maxItems then s.refuse .failed
  else if s.queue.size = 0 then
    if s.browserWorks then { s with revision := s.revision + 1 }.start (s.queue.append new)
    else s.refuse .failed
  else { s with queue := grown, revision := s.revision + 1 }

def remove (s : State) (index : Nat) : State :=
  let queue := s.queue.remove index
  let edited := { s with queue := queue, revision := s.revision + 1 }
  if s.queue.size = 1 then edited.stopByItself -- "as at the start"
  else if index ≠ s.queue.current then edited
  else if ¬ s.browserWorks then s.refuse .failed
  else
    let edited := { edited with position := 0, reload := false, noLength := !s.settled }
    if index + 1 < s.queue.size ∨ s.play = .stopped then edited
    -- "Nobody asked for either stop, so what's loaded next plays."
    else { edited with play := .stopped, byItself := true }

def place (s : State) : Place → Nat
  | .front n => n.toNat
  | .current => s.queue.current
  | .back n => s.queue.size - 1 - n.toNat
  | .past n => s.queue.size + n.toNat

def edit (s : State) : Edit → State
  | .remove p =>
    if s.place p < s.queue.size then s.remove (s.place p) else s.refuse .badRequest
  | .jump p =>
    if s.place p < s.queue.size then s.goTo (s.place p) else s.refuse .badRequest
  | .move p t =>
    if s.place p < s.queue.size ∧ s.place t < s.queue.size then
      if s.place p = s.place t then s
      else { s with queue := s.queue.move s.shuffle (s.place p) (s.place t)
                    revision := s.revision + 1 }
    else s.refuse .badRequest

def setShuffle (s : State) (on : Bool) (picked : Picked) : State :=
  if on = s.shuffle then s
  else { s with shuffle := on, revision := picked.revision
                queue := if on then s.queue.shuffleOn picked.order else s.queue.shuffleOff }

def fillCount (s : State) (room : UInt8) : Nat := maxItems - room.toNat - s.queue.size

def step (s : State) (op : Op) (picked : Picked) : State :=
  match op with
  | .next => s.next
  | .previous => s.previous
  | .play => s.setPlay .playing
  | .pause => s.setPlay .paused
  | .stop => s.setPlay .stopped
  | .load song => (s.replace (s.number [song]) 0 picked.order).numbered 1
  | .append songs =>
    let new := s.number songs.list
    (s.add new (s.queue.append new)).numbered new.length
  | .playNext songs =>
    let new := s.number songs.list
    (s.add new (s.queue.playNext new)).numbered new.length
  | .replace songs current =>
    let new := s.number songs.list
    (s.replace new (current.toNat % new.length) picked.order).numbered new.length
  | .edit e => s.edit e
  | .staleEdit _ => s.refuse .failed
  -- "With one item or none it's an Ack that changes nothing."
  | .keepCurrent =>
    if s.queue.size ≤ 1 then s
    else { s with queue := s.queue.keepCurrent, revision := s.revision + 1 }
  | .setShuffle on => s.setShuffle on picked
  | .setRepeat mode => { s with repeatMode := mode }
  | .ended => { s with noLength := false }.ended
  | .elapse ms =>
    { s with noLength := false
             position := if s.play = .playing then s.position + ms.toNat else s.position }
  | .browser works => { s with browserWorks := works }
  | .settle => { s with noLength := false }
  | .fill room =>
    let new := s.number (List.replicate (s.fillCount room) .a)
    if new.isEmpty then s else (s.add new (s.queue.append new)).numbered new.length

/-- Whether a shuffle may have picked this. Where the order comes out as it was, "a change of order
adds one to the revision" doesn't say if turning shuffle on or off still does. -/
def mayPick (s : State) (op : Op) (picked : Picked) : Bool :=
  let after := (s.step op picked).queue.order
  picked.order == after &&
    match op with
    | .setShuffle on =>
      if on = s.shuffle then picked.revision == s.revision
      else
        (picked.revision == s.revision + 1 || (after == s.queue.order && picked.revision == s.revision)) &&
        (!on || isShuffleOf (s.queue.order.take (s.queue.current + 1))
          (s.queue.order.drop (s.queue.current + 1)) after)
    | _ => picked.revision == (s.step op picked).revision

end State

def picks : Op → Bool
  | .load _ | .replace .. | .setShuffle _ => true
  | _ => false

def check (s : State) (op : Op) (picked : Option Picked) : Option State :=
  let ready := { s with status := .ok, settled := s.settlesAtOnce || op = Op.settle }
  if picks op then picked.bind fun p => if ready.mayPick op p then some (ready.step op p) else none
  else if picked.isNone then some (ready.step op default) else none

def observe (s : State) : Observable :=
  let q := s.queue
  let index := if q.size = 0 then noIndex else UInt32.ofNat q.current
  let song := if q.size = 0 then 0 else q.item.song.id
  -- With repeat one this song comes again, and the page would play a queued one first.
  let next := if s.repeatMode = .one then 0
    else (q.order[q.current + 1]?.map (·.song.id)).getD 0
  let whilePlaying (id : UInt8) := if s.play = .playing then some id else none
  { status := s.status, play := s.play, index := index, revision := s.revision,
    shuffle := s.shuffle, repeatMode := s.repeatMode, nextSong := next, items := q.order,
    track := if s.settled then some
        { song := song, index := index
          position := if s.play = .stopped then none else some (UInt32.ofNat s.position)
          pageSong := whilePlaying song, pageNext := whilePlaying next }
      else none }

/-! ## What always holds -/

def Queue.Sound (q : Queue) : Prop :=
  (q.order = [] ∨ q.current < q.order.length) ∧ q.order.length ≤ maxItems ∧ q.order.Perm q.original

theorem insertAt_perm (index : Nat) (new list : List Item) :
    (insertAt index new list).Perm (new ++ list) := by
  have h : (insertAt index new list).Perm (new ++ (list.take index ++ list.drop index)) := by
    unfold insertAt
    rw [← List.append_assoc, ← List.append_assoc]
    exact List.Perm.append_right _ List.perm_append_comm
  rwa [List.take_append_drop] at h

theorem insertAt_length (index : Nat) (new list : List Item) :
    (insertAt index new list).length = new.length + list.length := by
  rw [(insertAt_perm index new list).length_eq, List.length_append]

theorem shuffled_perm (first rest picked : List Item) :
    (shuffled first rest picked).Perm (first ++ rest) := by
  unfold shuffled
  split
  · rename_i h
    simp only [isShuffleOf, Bool.and_eq_true, beq_iff_eq, List.isPerm_iff] at h
    obtain ⟨⟨hfirst, hrest⟩, _⟩ := h
    have := hrest.append_left (picked.take first.length)
    rwa [List.take_append_drop, hfirst] at this
  · exact List.Perm.refl _

theorem itemAt_mem {l : List Item} {i : Nat} (h : i < l.length) : itemAt l i ∈ l := by
  simp [itemAt, List.getD, List.getElem?_eq_getElem h]

theorem min_pred_lt (n : Nat) (l : List Item) : l = [] ∨ min n (l.length - 1) < l.length := by
  cases l with
  | nil => exact .inl rfl
  | cons x xs => right; simp only [List.length_cons]; omega

theorem erase_length_le (l : List Item) (x : Item) : (l.erase x).length ≤ l.length := by
  rw [List.length_erase]; split <;> omega

namespace Queue

theorem empty_sound : Sound .empty := by simp [Sound, empty]

theorem goTo_sound {q : Queue} (h : q.Sound) (i : Nat) : (q.goTo i).Sound :=
  ⟨min_pred_lt _ _, h.2⟩

theorem append_sound {q : Queue} (h : q.Sound) (new : List Item) : (q.append new).Sound := by
  unfold append
  split
  · rename_i hle
    obtain ⟨hc, _, hp⟩ := h
    refine ⟨?_, by simpa [size] using hle, hp.append_right _⟩
    rcases hc with he | hc
    · cases new <;> simp [he, size]
    · have hne : q.size ≠ 0 := by unfold size; omega
      right; simp only [hne, ↓reduceIte, List.length_append]; omega
  · exact h

theorem playNext_sound {q : Queue} (h : q.Sound) (new : List Item) : (q.playNext new).Sound := by
  unfold playNext
  split
  · exact append_sound h new
  · split
    · rename_i hne hle
      obtain ⟨hc, _, hp⟩ := h
      simp only [size] at hne hle
      refine ⟨.inr ?_, ?_, ?_⟩
      · rcases hc with he | hc
        · simp [he] at hne
        · simp only [insertAt_length]; omega
      · simp only [insertAt_length]; omega
      · exact (insertAt_perm ..).trans ((hp.append_left new).trans (insertAt_perm ..).symm)
    · exact h

theorem remove_sound {q : Queue} (h : q.Sound) (i : Nat) : (q.remove i).Sound := by
  obtain ⟨_, hl, hp⟩ := h
  refine ⟨?_, Nat.le_trans (erase_length_le ..) hl, hp.erase _⟩
  unfold remove
  dsimp only
  split
  · exact min_pred_lt ..
  · exact min_pred_lt ..

theorem keepCurrent_sound (q : Queue) : q.keepCurrent.Sound :=
  ⟨.inr (by simp [keepCurrent]), by simp [keepCurrent, maxItems], List.Perm.refl _⟩

theorem move_sound {q : Queue} (h : q.Sound) (shuffle : Bool) (i j : Nat) :
    (q.move shuffle i j).Sound := by
  unfold move
  split
  · rename_i hi
    obtain ⟨_, hl, hp⟩ := h
    have hm : itemAt q.order i ∈ q.order := itemAt_mem hi
    have hq : (insertAt j [itemAt q.order i] (q.order.erase (itemAt q.order i))).Perm q.order :=
      (insertAt_perm ..).trans (List.perm_cons_erase hm).symm
    refine ⟨min_pred_lt .., by simpa only [hq.length_eq] using hl, ?_⟩
    dsimp only
    split
    · exact hq.trans hp
    · exact List.Perm.refl _
  · exact h

theorem shuffleOn_sound {q : Queue} (h : q.Sound) (picked : List Item) :
    (q.shuffleOn picked).Sound := by
  have hp := shuffled_perm (q.order.take (q.current + 1)) (q.order.drop (q.current + 1)) picked
  rw [List.take_append_drop] at hp
  obtain ⟨hc, hl, _⟩ := h
  refine ⟨?_, by simpa only [shuffleOn, hp.length_eq] using hl, hp⟩
  simp only [shuffleOn, hp.length_eq]
  rcases hc with he | hc
  · left; rw [he] at hp ⊢; exact hp.eq_nil
  · exact .inr hc

theorem shuffleOff_sound {q : Queue} (h : q.Sound) : q.shuffleOff.Sound :=
  ⟨min_pred_lt .., by simpa only [shuffleOff, ← h.2.2.length_eq] using h.2.1, List.Perm.refl _⟩

theorem replace_sound (new : List Item) (chosen : Nat) (shuffle : Bool) (picked : List Item) :
    (replace new chosen shuffle picked).Sound := by
  unfold replace
  split
  · rename_i hl
    split
    · rename_i hc
      simp only [Bool.and_eq_true, decide_eq_true_eq] at hc
      have hm : itemAt new chosen ∈ new := itemAt_mem hc.2
      have hp : (shuffled [itemAt new chosen] (new.erase (itemAt new chosen)) picked).Perm new :=
        (shuffled_perm ..).trans (List.perm_cons_erase hm).symm
      refine ⟨.inr ?_, by simpa only [hp.length_eq] using hl, hp⟩
      simp only [hp.length_eq]; omega
    · exact ⟨min_pred_lt .., hl, List.Perm.refl _⟩
  · exact empty_sound

end Queue

/-- The two orders hold the same items, no more than fit, and what plays is one of them. -/
def Invariant (s : State) : Prop := s.queue.Sound

namespace State

theorem goTo_sound {s : State} (h : s.queue.Sound) (i : Nat) : (s.goTo i).queue.Sound := by
  unfold goTo
  split
  · exact Queue.goTo_sound h i
  · exact h

theorem next_sound {s : State} (h : s.queue.Sound) : s.next.queue.Sound := by
  unfold next
  repeat' split
  all_goals first | exact h | exact goTo_sound h _

theorem previous_sound {s : State} (h : s.queue.Sound) : s.previous.queue.Sound := by
  unfold previous
  repeat' split
  all_goals first | exact h | exact goTo_sound h _

theorem ended_sound {s : State} (h : s.queue.Sound) : s.ended.queue.Sound := by
  unfold ended
  repeat' split
  all_goals first | exact h | exact goTo_sound h _

theorem setPlay_sound {s : State} (h : s.queue.Sound) (p : Play) : (s.setPlay p).queue.Sound := by
  unfold setPlay
  repeat' split
  all_goals exact h

theorem replace_sound {s : State} (h : s.queue.Sound) (new : List Item) (i : Nat)
    (picked : List Item) : (s.replace new i picked).queue.Sound := by
  unfold replace
  split
  · exact Queue.replace_sound ..
  · exact h

theorem add_sound {s : State} (h : s.queue.Sound) (new : List Item) (grown : Queue)
    (hg : grown.Sound) : (s.add new grown).queue.Sound := by
  unfold add
  repeat' split
  all_goals first | exact h | exact hg | exact Queue.append_sound h new

theorem remove_sound {s : State} (h : s.queue.Sound) (i : Nat) : (s.remove i).queue.Sound := by
  unfold remove
  dsimp only
  repeat' split
  all_goals first | exact h | exact Queue.remove_sound h i

theorem edit_sound {s : State} (h : s.queue.Sound) (e : Edit) : (s.edit e).queue.Sound := by
  cases e <;> simp only [edit] <;> repeat' split
  all_goals first | exact h | exact remove_sound h _ | exact goTo_sound h _
                  | exact Queue.move_sound h ..

theorem setShuffle_sound {s : State} (h : s.queue.Sound) (on : Bool) (picked : Picked) :
    (s.setShuffle on picked).queue.Sound := by
  unfold setShuffle
  split
  · exact h
  · dsimp only
    split
    · exact Queue.shuffleOn_sound h _
    · exact Queue.shuffleOff_sound h

theorem step_sound {s : State} (h : s.queue.Sound) (op : Op) (picked : Picked) :
    (s.step op picked).queue.Sound := by
  cases op with
  | next => exact next_sound h
  | previous => exact previous_sound h
  | play | pause | stop => exact setPlay_sound h _
  | load | replace => exact replace_sound h ..
  | append songs => exact add_sound h _ _ (Queue.append_sound h _)
  | playNext songs => exact add_sound h _ _ (Queue.playNext_sound h _)
  | edit e => exact edit_sound h e
  | keepCurrent =>
    simp only [step]
    split
    · exact h
    · exact Queue.keepCurrent_sound _
  | setShuffle on => exact setShuffle_sound h on picked
  | ended => exact ended_sound h
  | staleEdit | setRepeat | browser | settle | elapse => exact h
  | fill room =>
    simp only [step]
    split
    · exact h
    · exact add_sound h _ _ (Queue.append_sound h _)

end State

theorem inv_init (c : Config) (s : State) (h : init c = .ok s) : Invariant s := by
  cases h; exact Queue.empty_sound

theorem inv_check (s : State) (op : Op) (picked : Option Picked) (s' : State) (h : Invariant s)
    (hc : check s op picked = some s') : Invariant s' := by
  unfold check at hc
  dsimp only at hc
  split at hc
  · cases picked with
    | none => simp at hc
    | some p =>
      simp only [Option.bind_some] at hc
      split at hc
      · cases hc; refine State.step_sound ?_ op p; exact h
      · cases hc
  · split at hc
    · cases hc; refine State.step_sound ?_ op _; exact h
    · cases hc

def spec : RelationalSpec Config State Op (Option Picked) Observable Unit where
  init      := init
  check     := check
  observe   := observe
  Invariant := Invariant
  inv_init  := inv_init
  inv_check := inv_check
  init_ok   := ⟨{ settlesAtOnce := true }, _, rfl⟩

end PlayQueue
