# FAQ

This page answers the questions people ask most about using CICADA. For anything that is going wrong, see
[troubleshooting](troubleshooting.md).

## Is it legal to use?

On amateur bands, encryption is prohibited in most countries and frequency hopping is restricted. CICADA was developed
entirely into dummy loads, with the radios inside a shielded box. Using it on air, on any band, is your responsibility under your own licence. Read the
[disclaimer](../../DISCLAIMER.md) and [legal and safety](../legal-and-safety.md).

## Is it secure?

It is a carefully built and tested research project, not a security product, and **its cryptography has not been
independently audited**. Do not rely on it to protect anything that matters. [Encryption](encryption.md) says exactly
what it protects and what it does not.

## Is it post-quantum?

Yes, since v1.2.0. Pairing and joining agree the net's secret with a hybrid of SPAKE2 and ML-KEM-1024 (NIST FIPS 203),
so recovering it needs both broken, and everything after pairing is AES-256 with keys derived by HKDF-SHA256, which
keeps about 128 bits of strength against a quantum computer. A recording of a pairing or of a call stays safe even from
someone who later has one. The one case it does not cover is an attacker breaking the curve live, during the pairing
itself ([encryption](encryption.md), [security model](../developer/security-model.md)). Radios paired by v1.1.0 or
earlier must be paired again: v1.2.0 removes their keys at its first start.

## Which radios does it run on?

It has run on the AnyTone AT-D878UV, the AT-D878UVII Plus and the AT-D868UVE. The D878 models are the main development
and bench radios; the 868UVE was bench-tested against a D878UV during development and is in use as a hand radio. An 868
needs the board revision with the GD32F303VG chip: early 868 boards have too little RAM.

## Will installing it wipe my codeplug or calibration?

No. A flash writes only the application area of the radio's internal flash. The codeplug and the factory calibration
are on a separate NAND chip and are not touched, and the bootloader is never written. Back them up anyway, before you
start ([installing](installing.md)).

## Can I go back to the stock firmware?

Yes. Flash AnyTone's firmware file through the same USB bootloader, and the radio comes back with its codeplug and
calibration as they were ([installing](installing.md#going-back-to-stock-firmware)).

## Can a CICADA radio talk to a stock radio?

In the clear, yes: CICADA sends and receives ordinary DMR and FM. Encrypted, no: CICADA's encryption is its own and does
not interoperate with AnyTone's AES, and a stock radio hears an encrypted CICADA call as noise. On a hopping channel a
stock radio does not know where to listen.

## Can I use more than two radios?

Yes. Pair the first two, then the net's plan master invites each further radio ([adding a radio to your
net](pairing.md#adding-a-radio-to-your-net)): the new radio types the code as for pairing and receives the net's
existing secret, a member number and the hop plan, while every radio already in the net keeps its key and settings.
Every encrypted call is keyed for its sender's DMR ID, so two radios never share keys even when they start an over the
same way. That is why each radio in a net needs a DMR ID of its own, and keeps it while it holds the key.

There is no set limit on the number of radios. What a larger net does cost: one radio talks at a time (it is one
channel); Radio Check and the range test ask each radio in turn, about 2 seconds a radio; and a radio leaves the net
only by wiping its key, so removing a member means pairing the rest again.

## Do both radios need the same firmware?

Yes. Update every radio of a net to the same build, at the same time. A change to an over-the-air format can stop radios
on different builds from talking to each other.

## Do I have to set anything up before pairing?

No channel, mode or colour code: the pairing wizard sets the radio up for the exchange and puts everything back. You do
need the settings store armed, the starting radio's clock set, and, if you want hopping, a hop plan on the starting radio
([pairing](pairing.md#before-you-start)).

## Do the radios need GPS?

No. The net follows the plan master's clock, whatever it says; GPS is only one way to set that clock
([time sync](time-sync.md)).

## Why does a radio transmit when I have not pressed PTT?

Several features send short, authenticated data bursts on their own: time sync, **Tx Power = Auto**, **Plan Advert** (off
by default), pairing, and range-test echoes for another radio (**Keys & PTT > Range Replies**, on by default). Each of them
waits for a quiet channel. Keep every radio you test on a dummy load.

## Should I use Slow or Burst hopping?

**Slow** for everyday use. **Burst** hops far faster and only on encrypted calls, but at close range it loses about a
third of its voice frames; it is for weak-signal links ([hopping](hopping.md#what-hopping-costs)).

## Why does nothing hop, though Hopping says Slow?

The channel has no hop plan yet, or encryption is off on a Burst channel. **System > Status > Hopping** says `OFF`,
`ARMED` or `RUN n`. See [hopping](hopping.md#making-a-plan).

## Is my setting saved?

Yes, as soon as you change it: the menu title shows "Saved". A change made during a call is saved when the call ends.
If nothing survives a restart, the settings store is not armed ([installing](installing.md)).

## How do I change the volume?

With the volume knob, as on a stock radio. It is not in the menu.

## Can I hear or record audio through the USB cable?

No. The programming cable uses the radio's speaker-microphone socket, so while it is plugged in nothing can be played into
or recorded from the radio. To listen, unplug the cable.

## Where is Bluetooth?

The Bluetooth module can be switched on from the console, but its audio does not work yet, so it has no menu row.

## How do I report a problem?

See the project's [contributing guide](../../CONTRIBUTING.md). Include the build from `id`, the fault codes from
**System > About > Fault Log**, and what you did.
