# OBS Sport Replay Player

Add an OBS Sport Replay Player source and select a local MP4 file, or enable **Auto-play latest replay** to use the newest completed OBS Replay Buffer file when the source activates. Assign the source's **Speed Up**, **Speed Down**, **Pause/Resume**, and **Restart Replay** hotkeys in OBS Settings > Hotkeys. Speed changes by 10 percentage points, within 20% to 100%; the initial speed is 100%. The selected speed remains in effect when playback ends, the file is replaced, or playback is restarted. Pause keeps the last frame visible; restart clears it and starts the selected file from the beginning, even after EOF. Pause/Resume has no effect after EOF.

The source always restarts the current replay from frame zero when activated. It also supports optional looping, clearing the video at EOF, and closing media when inactive. Auto-play sources default to closing media when inactive.

Commands are processed in order; if the bounded command queue is full, the rejected command is logged. File replacement supersedes queued pause and restart commands for the previous file and starts the replacement playing. Speed commands remain effective across replacements. Restart starts playing, and commands queued after it apply to the restarted replay.

When loaded in OBS, the module listens for the Replay Buffer output's completed-save signal and stores the latest completed MP4 path without starting playback or modifying Replay Buffer settings. Playback still starts only through the source's configured file and existing playback controls.

## I/O cancellation limitation

ReplayCore's FFmpeg file open and read operations do not have an interrupt callback. A file replacement or source shutdown wakes a worker waiting for a frame, but cannot interrupt an FFmpeg operation already blocked in I/O. Source destruction waits for that operation and the worker to finish.
