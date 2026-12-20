# Release Checklist

Only the **most fragile** checks. Add newer versions at the top (like [CHANGELOG.md](CHANGELOG.md)).

- `[x]` — tested & works
- `[-]` — tested & broken
- `[ ]` — not tested yet

> **Note:** Audio checks reflect results on dev hardware — behavior may vary with other audio devices, firmware or PS4 model.

---

## [v3.0.0]

- [X] **Launch & `L2` reload** — payload starts cleanly, unloads, and restarts with no hang
- [x] **Connect & game audio** — pairs/connects and plays clearly with no noticeable stutter or dropouts
- [x] **Volume `>100%` & AVRCP** — `0–150%` has no harsh clipping, jumps, or dead mute
- [x] **EQ / DSP & presets** — toggling EQ, Bass boost, Night mode, Mono, Balance, and `TouchPad` presets causes no crackle or drop
- [x] **Saved profiles** — per-device volume, preset, EQ, and Joint stereo restore after reconnect/forget
- [x] **LAN security** — `Local-only` blocks PC (PS4 app still works); `PIN` rejects wrong PIN and unlocks right one
- [x] **Web UI sync** — all 4 tabs load and match PS4 app state
- [X] **Clean `Circle` exit** — no `CE-34878-0`, audio keeps playing
- [x] **Logs & `R2` update** — no errors in `app.log` / `worker.log` (`R2` downloads if testing a release)
