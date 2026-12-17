# Changelog

## Unreleased

- New look: modern instrument style. Flat graphite panels with a cyan accent, a large numeric dBm readout, a segmented bar-graph S-meter instead of the analogue dial and 7-segment display, status chips in the top bar, a clearer graticule
- Linux: anti-aliased text through Xft (Inter if installed, otherwise the system sans-serif). Building now needs `libxft-dev`
- Windows: Bahnschrift for the large readout (Windows 10 and later), Segoe UI elsewhere

## 0.2-beta – 2026-12-17

- Automatic reconnect: a lost CAT connection no longer stops logging. The port is reopened every 10 seconds, the radio settings saved at Start are kept, and the outage is written to the events file as automatic markers (`automatic` = 2 lost, 3 restored). The timeline shades the outage and breaks the line
- Markers with text: M takes the time at once and asks what happened; Esc saves the marker without text as M1, M2, …
- Marker comparison: click a marker to see the median noise of the selected channel 30 minutes before and after it (up to the neighbouring marker) and the difference
- Daily profile view (third view, V): channels × 24 local hours, hourly median of the last 7 or 14 days (R), value and sample count under the mouse
- Settings window (S): serial port list (Linux `/dev/serial/by-id`, Windows friendly names with the Enhanced COM Port), CAT rate, cycle time, alarm threshold, mode, preamp, ATT, AGC, NB, channel editor. Saving rewrites the config, keeps the `scal=` lines and reloads channels and history
- Platform layer: text input with accents, editing keys, mouse wheel, serial port listing
- Demo: D simulates a lost connection; the sample marker sits where the simulated 40 m evening noise stops

## 0.1-beta – 2026-11-17

First beta.

- Noise floor logging on up to 16 channels, low-percentile estimate per channel
- Timeline and heatmap views (1 h / 6 h / 24 h / 7 d)
- 24-hour baseline per channel, alarm with automatic marker
- Manual markers (M key)
- Daily CSV logs (noise and events), last 14 days loaded at start-up
- Fixed receiver settings during measuring, full per-band restore
- FT-891 native CAT and optional Hamlib backend (Linux)
- Linux (X11) and Windows (Win32) builds from the same source
- English (default) and Hungarian interface
- Licensed under GPL-3.0-or-later
