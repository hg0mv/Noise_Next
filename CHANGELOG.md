# Changelog

## Unreleased

- Tuning is checked: after every band change the frequency is read back from the radio; if the radio did not go there, the command is sent again (3 tries, a little longer wait each time). A channel the radio still does not tune to is skipped in that cycle instead of logging the noise of the wrong band, and the right panel names it (*Did not tune*)
- Slow CAT interfaces: an S0 / empty reading while the channel is clearly louder (12 dB or more) is asked again, twice at most, and not counted; the right panel shows how many were dropped in the last cycle
- The wait between readings adapts itself: read errors and dropped readings add time (up to +600 ms), every good reading takes a little back
- Settings: **Slow CAT** button (settle 800 ms, 6 readings, 400 ms apart) and **Default** (400 ms, 10, 100 ms)
- Settings window: settle time, readings per channel and the time between readings can be set (`settle_ms`, `samples`, `sample_ms`); slow CAT interfaces need more than 100 ms. Next to the cycle time the window shows how long one round over all channels takes
- The right panel shows how long the last cycle took, in amber when it is longer than the cycle time (the next cycle then starts at once)
- Hamlib: the mode is set once per cycle and Stop restores only the frequency and mode of Start (Hamlib has no per-band memory), so slow radios (FT-857 at 9600 baud) switch bands and stop faster
- Radio / CAT window (C, or Settings → Radio / CAT…), taken over from SSTV Next: built-in FT-891 CAT, Hamlib through the program's own `rigctld` with a searchable model list (any radio Hamlib knows), or a `rigctld` that already runs; serial port list, CAT rate (Hamlib: *Default*), DTR/RTS kept on, and *Save and test* that connects at once and shows the frequency and the S-meter
- Hamlib now runs as `rigctld` instead of being linked in: no special build (`make HAMLIB=1` is gone), and it works on Windows too. The Windows package carries Hamlib 4.6.5 in its `hamlib` folder
- Reconnect works with Hamlib as well: the program's rigctld is restarted when the radio is back
- New config keys: `backend=rigctld`, `rig_name`, `rig_server`, `dtr_on`, `rts_on`
- The Settings window shows the radio in a summary box; port and CAT rate moved to the Radio / CAT window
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
