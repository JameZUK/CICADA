# Encryption

This page explains what CICADA's voice encryption does, how to turn it on, what it protects and what it does not.

> **Before you transmit:** encryption is prohibited on amateur bands in most countries, and every CICADA development
> transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../DISCLAIMER.md) and
> [legal and safety](../legal-and-safety.md) before you turn encryption on. The cryptography has not been independently
> audited: do not rely on it to protect anything that matters.

## What it does

CICADA encrypts DMR voice with **AES-256**. The radio's baseband chip compresses speech into small voice frames; CICADA
encrypts those frames on their way to the transmitter and decrypts them on their way back, so the signal on the air is an
ordinary DMR transmission of the usual width, and an encrypted call reaches as far as a clear one.

**It is post-quantum.** The secret every key comes from is agreed when the radios are paired, by a hybrid key exchange:
SPAKE2, authenticated by the six-digit code, together with ML-KEM-1024 (NIST FIPS 203, its highest security level). The
keys made from it are AES-256 keys, derived with HKDF-SHA256, and a quantum computer leaves symmetric cryptography of that
size with about 128 bits of strength, still out of reach. So a recording of a pairing or of a call gives nothing away,
even to someone who later has a quantum computer. What is not defended is an attacker who can break the curve *during* a
pairing and transmit on its channel then ([security model](../developer/security-model.md)).

What makes it different from the encryption in AnyTone's own firmware is that **the key is never the same for long**:

- Every key is derived from the **root seed** the two radios agreed when they were paired ([pairing](pairing.md)). The
  seed is never transmitted.
- Each **channel** gets its own key, derived from the seed and the channel's frequency and colour code. Pairing once covers
  every channel.
- The key moves with **time**: each transmission is keyed from the 30-second period it starts in. The receiver works out
  the period from its own clock and a small hint in the transmission, so the two clocks need not agree to the second, but
  a radio whose clock is hours wrong cannot decrypt anything.
- Every **press of PTT** starts a fresh, never-repeated position in the key stream. The two paired radios draw from
  separate halves of that space, so they can never reuse each other's key stream.

Stock AnyTone firmware uses a fixed key typed into the codeplug, so one leaked key opens every call made with it, past or
future. CICADA's radios share only the seed, and the keys they use change on their own.

## Turning it on

Encryption is a setting of each channel, **Off** on a new channel.

- **Channel > Encryption**: Off / On. Also on the **Quick** page.
- A side key set to **Digi Encrypt** turns it on and off ([Keys & PTT](menus/keys-and-ptt.md)).

Set it the same way on both radios' channel. Encryption is DMR only.

You can see the state at a glance: a teal closed padlock and `AES-256` on the main screen when it is on; an amber, pulsing
open padlock and `Clear` when it is off.

<img src="../../assets/screens/main.png" width="320" alt="Encrypted: AES-256 in teal"> <img src="../../assets/screens/main_clear.png" width="320" alt="Clear: amber and pulsing">

## When the radio refuses to transmit encrypted

The radio would rather say no than send voice nobody can decrypt, or voice anyone could. When you press PTT on an
encrypted channel it refuses, and shows why, if:

| Message | Why | What to do |
|---|---|---|
| `NO KEY: PAIR FIRST` | The radio has no root seed, or pairing has not told it which half of the key stream it draws from. | [Pair](pairing.md). |
| `NO KEY: CLOCK NOT SET` | The clock reads earlier than the date this firmware was built, so the key would be wrong. | Set the clock ([time sync](time-sync.md)). |
| `NO KEY: IV LEASE` | The radio could not record its key-stream position safely (fault E-0602). | Restart; if it repeats, pair again. See [troubleshooting](troubleshooting.md). |

## Receiving

A receiving CICADA radio decrypts an encrypted call from the radio it is paired with on the same channel. Two settings in
**Hopping > Advanced** change how received calls are handled ([Hopping menu page](menus/hopping.md)):

- **Garble Mute** (On by default) mutes a call whose decryption has lost its place, instead of playing noise.
- **Clear RX** chooses how a clear call is received on a channel whose encryption is **off**: **Always relay** (the
  default) passes it through CICADA's own path; **Stock** lets the baseband play it directly, as a stock radio does.

A stock radio, or any other DMR receiver, hears an encrypted CICADA call as a normal DMR transmission and decodes it to
noise. CICADA's encryption does not interoperate with AnyTone's own AES.

## How well it works

Measured on the bench, two radios a short distance apart inside a shielded box, transmitters into dummy loads or attenuators, at a realistic
link level: about **98 % of voice frames decrypted exactly** (97.3-98.6 % over 12 overs in 3 runs), against about 99 % for
unencrypted voice through the same receiver. With one radio's clock set three hours wrong, not one of 1,140 test frames
decrypted, although every over was received.

## What it protects, and what it does not

| Protected | Not protected |
|---|---|
| What is said: the voice. | That a transmission is happening, when, for how long, and roughly where from. |
| Radio names, which travel encrypted with time sync. | The DMR call information sent outside the voice: this radio's DMR ID and the talk group or ID it calls. |
| The key itself: it never goes on the air, and a recorded pairing reveals nothing usable, even to a future quantum computer ([pair where no one can listen](pairing.md#what-pairing-does): the code still proves the radios to each other). | Unencrypted channels, FM, and anything sent with Encryption off. |
| A captured key's usefulness: it is tied to one channel and moves on with time. | A radio someone holds: the seed is stored sealed and **Wipe Keys** erases it, but a radio that is taken can still be used. |

Frequency hopping makes transmissions hard to find and follow; encryption is what protects their content
([hopping](hopping.md)).

## Where next

- [Pairing](pairing.md)
- [Time sync](time-sync.md)
- [Security menu page](menus/security.md)
