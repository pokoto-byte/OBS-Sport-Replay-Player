# OBS Sport Replay Player

OSRP version: 1.1.0

OBS Sport Replay Player is an OBS Studio source plugin for replaying local MP4 files. It provides fixed or scheduled playback speed, pause and frame stepping, a short instant jump backward, optional retained-frame history, and an optional mode that loads the latest completed OBS Replay Buffer save.

The plugin outputs video only. It does not output audio.

- Source ID: `obs_sport_replay_player`
- Module file: `obs-sport-replay-player.dll`

## Requirements and compatibility

- Windows, 64-bit OBS Studio.
- The plugin was built against OBS Studio 33.0.3 x64. Other OBS Studio versions have not been verified.
- Build requirements: CMake, a C++20 compiler, the libobs SDK, and the OBS FFmpeg development libraries (`avformat.lib`, `swscale.lib`), as referenced by `CMakeLists.txt`.
- The CMake project compiles ReplayCore from `..\..\PokotoReplayPlayer\ReplayCore` relative to the plugin directory. ReplayCore is not a separately installed library.
- Auto-play latest replay requires an OBS Replay Buffer output. The plugin does not create or configure the Replay Buffer.

## Installation in OBS

1. Build the plugin for x64 in Debug or Release. The build produces `obs-sport-replay-player.dll`.
2. Copy `obs-sport-replay-player.dll` into the 64-bit plugins folder of your OBS Studio installation (for a standard installation, `obs-plugins\64bit` under the OBS Studio program folder).
3. Start OBS Studio.
4. Add an **OBS Sport Replay Player** source to a scene.

The DLL location depends on your OBS installation. No specific local folder is required.

## Manual MP4 playback

Leave **Auto-play latest replay** disabled, then select a file in **MP4 file** (Media & Replay section). Playback uses the selected file. Activating the source restarts the current replay from frame zero.

## Auto-play latest replay

Enable **Auto-play latest replay** to disable the **MP4 file** field. When the source activates, the plugin loads the latest completed Replay Buffer save. If no save is known, the source has no media loaded.

**Close media when source becomes inactive** is enabled by default for auto-play sources, unless you set that option explicitly.

## Replay Buffer integration

When the plugin loads, it finds the OBS Replay Buffer output, listens for its completed-save signal, and records the latest completed MP4 path reported by the output. Receiving a save does not start playback and does not change Replay Buffer settings. Playback starts only through the source's activation and playback controls.

## OSRC External Replay Selection

External replay selection is an optional integration exposed through the OBS WebSocket vendor API v3 or newer. It is disabled by default for each source and requires **Auto-play latest replay** to be enabled. It is independent of Replay Buffer save detection; Replay Buffer integration is not required to select an external replay.

The registered vendor is `PokotoReplayPlayer`, with the request `LoadTemporaryReplay`. The request takes these parameters:

- `sourceUuid`: UUID of the OBS Sport Replay Player source.
- `file`: absolute path to an existing local MP4 file.

A request for an active source loads the file immediately. For an inactive source, the file is held pending and loaded when that source activates. This request does not persistently change the configured **MP4 file** or `auto_play_latest_replay` setting. Existing source hotkeys remain unchanged.

Automatic reset to the latest Replay Buffer file on the next Replay Buffer saved event is not implemented as a dedicated mechanism yet.

## Fixed Speed (20-100%)

**Fixed Speed (%)** sets the normal playback speed from 20% to 100% in steps of 5. The default is 100%. The control is disabled while **Enable Dynamic Speed** is enabled.

The **Speed Up** and **Speed Down** hotkeys change the speed by 10 percentage points, limited to 20% to 100%. The selected speed remains in effect when playback ends, the file is replaced, or playback is restarted.

## Dynamic Speed with three configurable events

Enable **Enable Dynamic Speed** to use scheduled speed changes. Each of the three events has:

- **Event N Enabled**
- **Event N Time (seconds)**, from 0 to 3600, measured as the video position
- **Event N Speed (%)**, from 20% to 100% in steps of 5

When playback reaches an event's time, the speed changes to that event's speed. Events are applied in time order, and each applies until the next due event.

Default events (Dynamic Speed itself is disabled by default):

- Event 1: enabled, 0 seconds, 100%
- Event 2: enabled, 2 seconds, 70%
- Event 3: enabled, 8 seconds, 100%

## Pause/Resume and Restart

The **Pause/Resume** hotkey toggles playback. Pausing keeps the last frame visible. Pause/Resume has no effect after the end of the file (EOF).

The **Restart Replay** hotkey restarts the selected file from the beginning and starts playback. It clears the current frame first, and it works after EOF.

## Next Frame and Previous Frame

The **Next Frame** and **Previous Frame** hotkeys pause playback and move one frame forward or backward.

Previous Frame moves backward through retained frames. It requires **Enable Frame History** and at least one retained frame before the current position. Without retained frames, it has no effect.

## Instant Jump Backward 2s

The **Instant Jump Backward 2s** hotkey pauses playback and moves to the position 2 seconds earlier. If retained frames cover that position, the plugin uses them. Otherwise, it seeks in the loaded file.

## Frame History and configurable RAM budget

**Enable Frame History** is enabled by default. It stores recently presented frames so that backward navigation can use them.

**Frame History Memory (MB)** sets the RAM budget for stored video frames. The range is 32 to 512 MB, and the default is 256 MB. When the budget is reached, the oldest frames are removed. The budget is an estimate that includes a fixed per-entry overhead allowance, not a hard limit on total process memory. Deactivating the source clears the frame history.

## Loop playback

**Loop playback** is disabled by default. When enabled, playback restarts from the beginning when it reaches the end of the file. When disabled, playback stops at EOF.

## Clear video at EOF

**Clear video when playback ends** is enabled by default. When playback reaches EOF and looping is disabled, the output video is cleared. When this option is disabled, the last frame remains visible.

## Close media when inactive

**Close media when source becomes inactive** releases the loaded media when the source is deactivated. Activating the source loads the media again. Auto-play sources enable this option by default, unless you set it explicitly.

## Currently loaded replay

**Currently loaded replay** is a read-only information field. Its tooltip shows the path of the loaded file, or "No media loaded" when no media is loaded.

## OBS hotkey configuration

Assign the source hotkeys in **OBS Settings > Hotkeys**:

- Speed Up
- Speed Down
- Pause/Resume
- Next Frame
- Previous Frame
- Instant Jump Backward 2s
- Restart Replay

Commands are processed in order. The command queue is bounded to 128 entries. If the queue is full, the rejected command is logged. Replacing the file supersedes queued pause and restart commands for the previous file. Speed commands remain effective across file replacements. A restart starts playback, and commands queued after it apply to the restarted replay.

## Known limitations

- The plugin outputs video only.
- Manual playback accepts MP4 files selected through the file picker.
- Auto-play depends on the OBS Replay Buffer completed-save signal. Without a completed save, no file is loaded.
- Previous Frame requires Frame History and retained frames.
- Enabling Dynamic Speed disables the Fixed Speed control.
- The Frame History budget is an estimate, not a hard process memory limit.
- FFmpeg cancellation is cooperative. The plugin requests cancellation when media is replaced, the source is closed, or the source is destroyed. An FFmpeg operation that is already blocked may take time to return, and OBS output or worker shutdown may still wait. Immediate shutdown is not guaranteed under all circumstances.
- The cancellation and frame-output synchronization changes have been verified by build and code review. Runtime testing in OBS for these changes is pending.
- Only OBS Studio 33.0.3 x64 has been used for building. Other OBS versions have not been verified.
- This plugin has not been certified for production use.
- Animated Rewind is not included. It was experimental and was removed.
- The OBS WebSocket vendor `PokotoReplayPlayer` exposes `LoadTemporaryReplay` for sources with **Auto-play latest replay** enabled. Requests for inactive sources are applied when the source activates; active sources load the selected replay immediately.
