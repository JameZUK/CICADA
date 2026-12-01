# Menu 3: Security

This page describes the Security page: pairing two radios, and wiping this radio's keys.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Pairing transmits. Read the
> [disclaimer](../../../DISCLAIMER.md) and [legal and safety](../../legal-and-safety.md) first.

<img src="../../../assets/screens/menu_encrypt.png" width="320" alt="The Security page">

Encryption itself is a setting of each channel: **Channel > Encryption** ([Channel](channels.md)).

| Row | Type | What it does |
|---|---|---|
| Pair Radios | action | Opens the pairing wizard: start on one radio, join on the other. Opening it transmits nothing; choosing to start does. See [pairing](../pairing.md). |
| Wipe Keys | action, asks first | **Erases** the pairing key, the menu settings, the channels and the hop plans, then restarts the radio. Pair again afterwards. |

## Wipe Keys in detail

<img src="../../../assets/screens/menu_confirm.png" width="320" alt="Wipe Keys asks you to press OK again">

Wipe Keys asks you to press **GREEN** again. It then:

- erases the pairing key (the root seed) by destroying the key that seals it, so no copy left on the NAND can be read;
- deletes the menu settings, which come back at their defaults;
- deletes the channels, which come back as the starter channels at the next start;
- deletes every hop plan and this radio's plan mastership;
- restarts the radio.

It keeps the **Radio Name** and **Radio ID**. It is refused during a call (`BUSY - AFTER THE CALL`).

Use it before you hand a radio on, or to start a radio afresh. To reset only the menu settings, and keep the key and the
channels, use **System > Reset Settings** ([System](system.md)).
