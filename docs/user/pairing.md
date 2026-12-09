# Pairing

This page shows how to pair two radios, so that they share the secret every encrypted call and every hop is derived from,
and how to bring another radio into a net that already exists.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Pairing transmits. Read the
> [disclaimer](../../DISCLAIMER.md) and [legal and safety](../legal-and-safety.md) first.

## After updating from v1.2.0 or earlier

Later firmware sends its data (pairing, joins, time sync, Radio Check) in a new, error-corrected format that v1.2.0
and earlier cannot read, and it cannot read theirs. **Update every radio of a net together.** A radio that hears one
still on the earlier format shows **OLD RADIO: NEEDS UPDATE**; a pairing or invite with it ends with *The other radio
runs an older version: update.*

## After updating from v1.1.0 or earlier

The first time a radio starts v1.2.0 it removes a key stored by older firmware, because that key came from a pairing that
a recording could later break. It shows **OLD KEY REMOVED - PAIR** for a moment. The radio keeps its name, DMR ID,
channels and hop plans; only the key and the net membership that came with it go. Pair the radios of the net again
before an encrypted call: until then, pressing PTT on an encrypted channel shows **NO KEY: PAIR FIRST**.

<img src="../../assets/screens/main_oldkey.png" width="320" alt="OLD KEY REMOVED - PAIR on the main screen">

## What pairing does

Pairing gives two radios the same 32-byte secret, the **root seed**, without ever sending it. One radio shows a six-digit
code, you type it into the other, and the two radios run a password-authenticated key exchange (SPAKE2) over the air
with that code as the password, together with a post-quantum key exchange (ML-KEM-1024). The secret comes from both.
Each radio then proves to the other that it arrived at the same secret, so a mistyped code is caught by the radios
themselves; there is nothing for you to compare.

When it finishes:

- both radios hold the new root seed, and every channel's encryption key and hop sequence now come from it;
- the starting radio hands over its **hop plan**, if it has one ([hopping](hopping.md)), and becomes the **plan master**
  and the net's **time authority** ([time sync](time-sync.md)); the joining radio follows it;
- the joining radio sets its clock from the starting radio straight away;
- both radios save the new key, role and plan.

If the starting radio has no hop plan, mastership does not change. Make sure one radio is the master, by using
**Hopping > Take Master** on the starting radio before you pair (it transmits nothing): the net needs a master for its
time even if you never hop.

The code is the only secret you handle. Someone who records the whole pairing learns nothing they can use, even with a
quantum computer later: recovering the secret would need both exchanges broken. Someone who joins in gets one guess
per attempt. After five wrong codes the radio refuses to pair for five minutes.

Pairing takes longer than it did before v1.2.0: each radio's part of the post-quantum exchange is about 1.5 KB, which
takes about 13 seconds to send, and on a weak link a second or third try. The radios repeat by themselves.

> **Pair where no one can listen.** The code is still what proves the radios to each other. An attacker who could
> break elliptic curves *while* you pair, and transmitted on the pairing channel at that moment, could put themselves
> between the radios. Pair and invite where the exchange cannot be received: the bench radios are paired inside a
> shielded box. [Security model](../developer/security-model.md#limits) has the details.

**Pairing makes a new net of two.** To add a third radio (and more) to a net that already exists, its master
**invites** it ([below](#adding-a-radio-to-your-net)): the new radio receives the net's existing secret, and the radios
already in the net change nothing. Pairing a member with another radio instead gives those two a new seed and leaves
the rest of the net behind.

## Before you start

- Both radios run the **same CICADA build**, and both have had their settings store armed ([installing](installing.md),
  step 6). An unarmed radio pairs, but cannot save the result.
- The **starting radio's clock is set** ([time sync](time-sync.md)). The hop plan travels encrypted, so a radio whose
  clock is not set cannot send it.
- The starting radio is the plan master (**Hopping > Take Master**), and if you want a hop plan, it is made there first
  ([hopping](hopping.md)).
- Put both radios on dummy loads, **2-3 m apart**. Side by side, each overloads the other's receiver.

You do not need to set the channel, mode, colour code or slot. For the exchange the radio switches itself to DMR, Colour
Code 1, Time Slot 1, no hopping, on the pairing channel, and puts all of it back when the pairing ends, however it ends.

## Step by step

Open **Menu > Security > Pair Radios** on **both** radios. One screen follows another; **RED** cancels at any step.

<img src="../../assets/screens/menu_encrypt.png" width="320" alt="The Security page: Pair Radios and Wipe Keys">

### 1. The pairing channel (both radios)

The first screen shows the pairing channel, **440.000 MHz** unless you change it. **Both radios must show the same
channel.** Press **GREEN** to accept it, or **\*** to type another: six digits in kHz (`441500` is 441.500 MHz), **\***
deletes a digit, **GREEN** sets it. A channel this radio may not transmit on is refused on the spot.

<img src="../../assets/screens/pair_channel.png" width="320" alt="The pairing channel screen"> <img src="../../assets/screens/pair_channel_edit.png" width="320" alt="Typing a pairing channel in kHz">

<img src="../../assets/screens/pair_channel_refused.png" width="320" alt="A pairing channel this radio may not use">

### 2. Which radio starts?

The radio asks whether the other radio is already showing a code. On the first radio choose **1 No - start here**. On the
second, once the first shows its code, choose **2 Yes - join it**. Use **UP**/**DOWN** and **GREEN**, or press **1** or
**2**.

<img src="../../assets/screens/pair_choose.png" width="320" alt="Choosing whether to start or to join">

Starting transmits: the starting radio repeats its offer at low power until a radio joins.

### 3. The starting radio shows its code

Read the code to whoever holds the other radio. It is valid for **five minutes**; the countdown shows what is left.

<img src="../../assets/screens/pair_code.png" width="320" alt="The starting radio shows a six-digit code">

When the joining radio answers, its share of the key arrives in pieces and **Receiving key** counts up to 100 %. On a weak
link that can take a second or third airing; the radios repeat by themselves, and the pieces already received are kept.

<img src="../../assets/screens/pair_code_key.png" width="320" alt="The starting radio receiving the joining radio's key, 45 %">

### 4. The joining radio types it

Type the six digits (**\*** deletes one) and press **GREEN** (JOIN). The radio starts listening for the starting radio.

<img src="../../assets/screens/pair_enter.png" width="320" alt="Typing the code on the joining radio"> <img src="../../assets/screens/pair_listening.png" width="320" alt="The joining radio looks for the code">

The joining radio counts the starting radio's key arriving in the same way.

<img src="../../assets/screens/pair_listening_key.png" width="320" alt="The joining radio has received the starting radio's key, 100 %">

### 5. Connecting, then paired

Both radios show **CONNECTING**: they find each other, check the code between themselves, and the starting radio hands
over its hop plan. When the plan has arrived, both say **PAIRED**, and the key, role and plan are saved. The plan is
saved on this radio's channel with the same frequency and colour code as the starting radio's channel, so select that
channel to hop with the net. If this radio has no such channel, the plan goes on the channel it is on.

<img src="../../assets/screens/pair_connecting.png" width="320" alt="Connecting: found, codes match, sharing the hop plan"> <img src="../../assets/screens/pair_done.png" width="320" alt="Paired and saved">

If the radio could not write the new key or plan to its NAND, **PAIRED** says so in red instead of "Saved": the new key
is in use now, but a restart brings back the old one. Arm the settings store ([installing](installing.md), step 6) and
pair again.

<img src="../../assets/screens/pair_done_unsaved.png" width="320" alt="Paired but not saved">

## Adding a radio to your net

Only the net's **plan master** invites (**Hopping > Take Master** shows MASTER on the radio that is). On the master,
**Pair Radios** offers a third choice:

- **On the master:** Menu > Security > Pair Radios, accept the pairing channel, then **3 Invite to my net**. It shows an
  **INVITE CODE**.
- **On the new radio:** Menu > Security > Pair Radios, the same pairing channel, **2 Yes - join it**, and type the code.

The two radios finish by themselves, as a pairing does. The new radio receives the net's secret, the next **member
number** and the master's hop plan, and its DMR ID is frozen; it says **JOINED** with its member number. The master
says **INVITED**, keeps its own key, plan and mastership exactly as they were, and afterwards tells the rest of the net
about its new member.

Before you invite:

- The new radio needs a **DMR ID no member of the net has**, whose last digits do not clash with a member's (the radio
  checks it and says "DMR ID can't join: change it"). **A DMR ID is never used twice in a net**, not even by a radio
  that was in the net before and was wiped: give such a radio a new DMR ID before it joins again. The encryption keys
  each call for its sender's DMR ID, and two radios with one ID would share keys.
- The master's clock is set and its hop plan saved (it is handed over encrypted).
- A pair made with an earlier build learns the other radio's DMR ID when it hears its name; until then the master says
  "This radio's net is not ready to invite yet". A Radio Check after the update fixes it.

## When it does not work

If anything goes wrong, both radios say **NOT PAIRED** with the reason, and **nothing was changed**: the previous key,
plan and role are still in use. **GREEN** tries again; **RED** leaves.

<img src="../../assets/screens/pair_fail.png" width="320" alt="Not paired, with the reason">

| The screen says | What it means, and what to do |
|---|---|
| Pairing was cancelled. | Someone pressed RED. |
| No radio joined in time. | (Starting radio.) Nobody joined within five minutes. Start again and join sooner. |
| No radio was found showing that code. | (Joining radio.) Check both radios are on the same pairing channel and the starter is still showing its code. |
| A radio is pairing with a different code. | (Joining radio.) A radio was heard, with another code. Check the digits. |
| The code didn't match. Check it and try again. | The two radios derived different secrets: a mistyped code. |
| The other radio stopped answering. | It was lost part-way. Move the radios a little further apart and try again. |
| Too many wrong codes. Wait 5 minutes. | Five failed attempts in a row lock pairing for five minutes. |
| The clock is not set, so the hop plan can't go. | (Starting radio.) Set its clock first ([time sync](time-sync.md)). |
| This radio refused the hop plan: update both. / The hop plan was not taken by the other radio. | The plan did not transfer. Check both radios run the same build. |
| Could not switch to DMR for the pairing. | The radio could not change mode. Restart it and try again. |
| Another pairing is undecided: finish it. | A pairing started from the console is still open. |
| This radio's DMR ID can't join: change it. / That radio's DMR ID can't join: change it. | (Invite.) The new radio's DMR ID is already in the net (perhaps from before it was wiped), or clashes with a member's. Give it a new DMR ID (System > Radio ID) and invite again. |
| The net could not take another radio. | (Invite.) The master's member list is full, or could not be saved. |
| Only the net's master can invite a radio. | Invite from the radio that shows MASTER. |
| This radio's net is not ready to invite yet. | No net key is stored, a member's DMR ID is not known yet, or the hop plan has not been saved. |
| The other radio runs an older version: update. | The two radios run CICADA builds whose pairing or data transport differs (a radio on v1.2.0 or earlier pairing with a later one). Update both. |

On the bench, pairing mostly fails when the two radios are close enough to overload each other. Distance is the first
thing to try.

## Pairing again, and un-pairing

- **Pairing again** replaces the key, role and plan on both radios. Pair again whenever one radio has been wiped, if
  the two radios no longer decrypt each other, or if an earlier pairing or invitation could have been recorded.
- **Security > Wipe Keys** erases the pairing key, the menu settings, the channels and the hop plans, then restarts the
  radio. It keeps the radio's name and DMR ID, and lifts the freeze on the DMR ID. See [Security](menus/security.md).
- **The DMR ID is frozen while the radio is paired.** Each encrypted call is keyed for the sending radio's DMR ID, and
  the other radios know it by that ID, so System > Radio ID refuses another value ("ID FROZEN: IN A NET") until Wipe
  Keys. Set the DMR ID before pairing.
- **Update every radio of a net together.** Firmware whose calls are keyed for the sender's DMR ID cannot open calls
  from v1.0.0, and the other way round; and radios whose pairing versions differ refuse each other.
- **Removing a radio from a net** is not provided: pair the remaining radios again (a new seed), and invite the others.

## Where next

- [Radio Check](radio-check.md): check the two radios hear each other.
- [Encryption](encryption.md) and [Hopping](hopping.md).
