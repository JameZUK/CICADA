# Pairing

This page shows how to pair two radios, so that they share the secret every encrypted call and every hop is derived from.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Pairing transmits. Read the
> [disclaimer](../../DISCLAIMER.md) and [legal and safety](../legal-and-safety.md) first.

## What pairing does

Pairing gives two radios the same 32-byte secret, the **root seed**, without ever sending it. One radio shows a six-digit
code, you type it into the other, and the two radios run a password-authenticated key exchange (SPAKE2) over the air
with that code as the password. Each radio then proves to the other that it arrived at the same secret, so a mistyped
code is caught by the radios themselves; there is nothing for you to compare.

When it finishes:

- both radios hold the new root seed, and every channel's encryption key and hop sequence now come from it;
- the starting radio hands over its **hop plan**, if it has one ([hopping](hopping.md)), and becomes the **plan master**
  and the net's **time authority** ([time sync](time-sync.md)); the joining radio follows it;
- the joining radio sets its clock from the starting radio straight away;
- both radios save the new key, role and plan.

If the starting radio has no hop plan, mastership does not change. Make sure one radio is the master, by using
**Hopping > Take Master** on the starting radio before you pair (it transmits nothing): the net needs a master for its
time even if you never hop.

The code is the only secret in the exchange. Someone who records the whole pairing learns nothing they can use, and
someone who joins in gets one guess per attempt. After five wrong codes the radio refuses to pair for five minutes.

**Pairing is between two radios.** The encryption splits its per-transmission counter space between exactly two radios
on one seed, so a net is a pair. Pairing either radio with a third gives those two a new seed and leaves the other one
behind.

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

Read the code to whoever holds the other radio. It is valid for **three minutes**; the countdown shows what is left.

<img src="../../assets/screens/pair_code.png" width="320" alt="The starting radio shows a six-digit code">

### 4. The joining radio types it

Type the six digits (**\*** deletes one) and press **GREEN** (JOIN). The radio starts listening for the starting radio.

<img src="../../assets/screens/pair_enter.png" width="320" alt="Typing the code on the joining radio"> <img src="../../assets/screens/pair_listening.png" width="320" alt="The joining radio looks for the code">

### 5. Connecting, then paired

Both radios show **CONNECTING**: they find each other, check the code between themselves, and the starting radio hands
over its hop plan. When the plan has arrived, both say **PAIRED**, and the key, role and plan are saved.

<img src="../../assets/screens/pair_connecting.png" width="320" alt="Connecting: found, codes match, sharing the hop plan"> <img src="../../assets/screens/pair_done.png" width="320" alt="Paired and saved">

If the radio could not write the new key or plan to its NAND, **PAIRED** says so in red instead of "Saved": the new key
is in use now, but a restart brings back the old one. Arm the settings store ([installing](installing.md), step 6) and
pair again.

<img src="../../assets/screens/pair_done_unsaved.png" width="320" alt="Paired but not saved">

## When it does not work

If anything goes wrong, both radios say **NOT PAIRED** with the reason, and **nothing was changed**: the previous key,
plan and role are still in use. **GREEN** tries again; **RED** leaves.

<img src="../../assets/screens/pair_fail.png" width="320" alt="Not paired, with the reason">

| The screen says | What it means, and what to do |
|---|---|
| Pairing was cancelled. | Someone pressed RED. |
| No radio joined in time. | (Starting radio.) Nobody joined within three minutes. Start again and join sooner. |
| No radio was found showing that code. | (Joining radio.) Check both radios are on the same pairing channel and the starter is still showing its code. |
| A radio is pairing with a different code. | (Joining radio.) A radio was heard, with another code. Check the digits. |
| The code didn't match. Check it and try again. | The two radios derived different secrets: a mistyped code. |
| The other radio stopped answering. | It was lost part-way. Move the radios a little further apart and try again. |
| Too many wrong codes. Wait 5 minutes. | Five failed attempts in a row lock pairing for five minutes. |
| The clock is not set, so the hop plan can't go. | (Starting radio.) Set its clock first ([time sync](time-sync.md)). |
| This radio refused the hop plan: update both. / The hop plan was not taken by the other radio. | The plan did not transfer. Check both radios run the same build. |
| Could not switch to DMR for the pairing. | The radio could not change mode. Restart it and try again. |
| Another pairing is undecided: finish it. | A pairing started from the console is still open. |

On the bench, pairing mostly fails when the two radios are close enough to overload each other. Distance is the first
thing to try.

## Pairing again, and un-pairing

- **Pairing again** replaces the key, role and plan on both radios. Pair again whenever one radio has been wiped, or if
  the two radios no longer decrypt each other.
- **Security > Wipe Keys** erases the pairing key, the menu settings, the channels and the hop plans, then restarts the
  radio. It keeps the radio's name and DMR ID. See [Security](menus/security.md).

## Where next

- [Radio Check](radio-check.md): check the two radios hear each other.
- [Encryption](encryption.md) and [Hopping](hopping.md).
