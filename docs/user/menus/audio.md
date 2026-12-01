# Menu 5: Audio

This page describes the Audio page: microphone levels, squelch, beeps and tones, and the sound profiles. These settings
apply to **all channels**. Volume is the volume knob, not a menu row.

<img src="../../../assets/screens/menu_saved.png" width="320" alt="The Audio page on a DMR channel"> <img src="../../../assets/screens/menu_voice_fm.png" width="320" alt="The Audio page on an FM channel">

Rows marked DMR or FM are shown only on a channel of that mode.

| Row | Mode | Values | Default | What it does |
|---|---|---|---|---|
| Mic Level DMR | all | 1-5 | 3 | Microphone level in DMR, and the microphone preamplifier in FM. 3 is the normal level. |
| Mic Level FM | FM | 1-5 | 3 | Microphone level in FM, as stock's analog mic level. 3 is normal. |
| Squelch Level | FM | 0-9 | 1 | Higher: only stronger signals open the squelch. |
| Key Tone | all | Off, On | On | The click when you press a key. |
| Roger Beep | all | Off, My Over, Their Over, Both | Off | A beep in **your** speaker at the end of an over: yours, theirs, or both. Nothing is transmitted. Their Over works on DMR only. |
| Squelch Tail | FM | Off, 55.2 Hz, 259.2 Hz | 259.2 Hz | When you let go of PTT on FM, the radio sends this tone for 250 ms, and a radio listening for the same tone mutes before the noise burst. Set both radios the same. |
| Sound | all | Normal, Mic Enhance, Indoor, Outdoor | Mic Enhance | Stock's Enhance Sound: the baseband chip's tone profiles. **Normal** is no equalisation, **Mic Enhance** shapes the microphone, **Indoor** shapes the speaker, **Outdoor** both. A change is never sent during a call. |
| Mic Gate | DMR | Off, On | On | Quiets the microphone between words on a digital transmission, which takes room noise and clicks out of the pauses. (Stock leaves this off.) |
| Vocoder | DMR | Stock, No NS, AGC, No NS+AGC | Stock | The vocoder's own options, on the radio that talks, from the next key: **No NS** turns its noise suppression off, **AGC** turns its own level control on. Stock runs noise suppression on and level control off. |

Audio cannot be judged through the USB cable: while the programming cable is plugged in, the radio's microphone and
speaker socket is in use. Unplug it to listen.
