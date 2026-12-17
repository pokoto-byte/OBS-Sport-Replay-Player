# Pokoto Replay Player

Add a Pokoto Replay Player source and select a local MP4 file. Assign the source's **Speed Up** and **Speed Down** hotkeys in OBS Settings > Hotkeys. Each press changes speed by 10 percentage points, within 20% to 100%; the initial speed is 100%. The selected speed remains in effect when playback ends or the file is replaced. Commands are processed in order; if the bounded command queue is full, the rejected command is logged.

## I/O cancellation limitation

ReplayCore's FFmpeg file open and read operations do not have an interrupt callback. A file replacement or source shutdown wakes a worker waiting for a frame, but cannot interrupt an FFmpeg operation already blocked in I/O. Source destruction waits for that operation and the worker to finish.
