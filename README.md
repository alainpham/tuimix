# tuimix - Broadcast yourself with pipewire on linux

tuimix is a Linux command-line TUI audio mixer fully written in C for extra low latency. It mixes existing
PipeWire sources like mics or desktop audio into a stereo virtual microphone to broadcast yourself with music and voice. It brings an opiniated processing chain with ducking of desktop audio when mics are active, limiter of desktop audio to −16 dBFS, high pass filter to reduce hum of low quality mics.

Just use AI to customize and patch it to your liking. It's a single .c file.

![tuimix in action](tuimix-demo.gif)

## Audio signal flow

```mermaid
flowchart TD
    Mic1["mic01-processed"]
    Mic2["mic02-processed"]
    Desktop["Desktop audio"] --> Monitor["from-desktop.monitor"]
    Monitor --> DesktopGain

    subgraph tuimix
        Mic1HPF["Optional 200 Hz high-pass"] --> Mic1Gain
        Mic2HPF["Optional 200 Hz high-pass"] --> Mic2Gain
        Mic1Gain["Mic 1 gain"] --> Mix["Stereo mix"]
        Mic2Gain["Mic 2 gain"] --> Mix
        Mic1Gain --> Detector["Speech detector"]
        Mic2Gain --> Detector
        DesktopGain["Desktop gain"] --> MonitorLimiter["Monitor limiter<br/>−16 dBFS ceiling"]
        MonitorLimiter --> Duck["Desktop ducking<br/>up to −16 dB"]
        Detector -. Gain control .-> Duck
        Duck --> Mix
        Duck --> MusicPorts["music_FL / music_FR"]
        Mix --> Limiter["Stereo-linked limiter<br/>−1 dBFS ceiling"]
    end

    Mic1 --> Mic1HPF
    Mic2 --> Mic2HPF
    Limiter -->|"Stereo FL / FR"| Output["to-caller virtual microphone"]
    Output --> App["Calling or recording app"]
    Monitor -->|"Original playback"| Playback["Headphones / speakers"]
    MusicPorts -->|"Processed playback (Space)"| Playback
```

Solid arrows carry audio. The dashed arrow shows how the shared speech
detector controls desktop gain when either microphone is active.

## Build and run

Install a C compiler, Make, pkg-config, and the PipeWire development headers
(`libpipewire-0.3-dev` on Debian and Ubuntu, `pipewire-devel` on Fedora). Run
tuimix as the same desktop user as your PipeWire session. A session manager
such as WirePlumber connects recording applications to the virtual microphone.
Applications that use PulseAudio need the PipeWire PulseAudio compatibility
service (`pipewire-pulse`).

```sh
make
./tuimix
```

For a system-wide install, build as your regular user and install as root.

```sh
make
sudo make install
```

This installs the executable at `/usr/local/bin/tuimix` and the launcher at
`/usr/local/share/applications/tuimix.desktop`. Select **tuimix** from your
desktop app menu to open the TUI in a terminal, or run `tuimix` directly.
Run `sudo make uninstall` to remove both installed files.

This mixes `mic01-processed`, `mic02-processed`, and
`from-desktop.monitor`. Select **to-caller** as the microphone in your calling
or recording app. Keep tuimix running during the call. If an existing
PipeWire virtual source already has that name and stereo input ports,
tuimix feeds it directly. Ctrl+C removes tuimix's links and any microphone
it created.

## Switch headphone or speaker playback

Press **Space** in the tuimix terminal to switch existing direct links from
the music inputs to playback sinks such as the Scarlett. tuimix connects its
`music_FL` and `music_FR` ports directly to those same playback destinations.
These ports carry the combined music inputs after their gain, mute, and fade
controls, the desktop limiter, and ducking. Press **Space** again to restore
the original links. tuimix also restores them on Ctrl+C.
The **Music playback** row shows which route is active. If no direct playback
links exist, the row shows that it is waiting for links.

On the default setup, this switches `from-desktop.monitor` playback.
`from-caller` remains connected to the Scarlett when it is routed separately,
and the Scarlett's hardware Direct Monitor setting works independently.

tuimix allows one running instance per user runtime directory. Stop the
running instance before starting tuimix with different inputs or an
alternative output name.

## Live level meters

Run `./tuimix` in a terminal to see one peak level in dBFS for each input
and the virtual microphone output. Each meter averages the left and right
peak amplitudes before converting to dBFS. The meters refresh every 125 ms. Each
input shows its gain in dB, including any live adjustment, and its current volume
as a percentage. Volume updates during fades, from 0% (muted) to 100%.
The input peak meters reflect both settings. The `3s` value shows the highest
averaged reading over the last three seconds.
The desktop input meter shows its level before monitor limiting and ducking.
The **Desktop limiter** readout shows its current gain reduction in dB.
The **Desktop ducking** readout shows the separate ducking reduction and
activation threshold below it. The output is measured after
ducking and limiting. The output row shows a red `LIMITER` indicator when
the limiter reduces the mix.

The **Output spectrum** shows the frequencies in the final stereo mix after
limiting. Frequency runs from 40 Hz to 20 kHz (or half the sample rate if
lower) on a logarithmic scale. The vertical scale runs from −90 to 0 dBFS.
Each frequency shows the stronger of the two channels. The spectrum fits
beneath the output meter when the terminal has enough rows.

- Press `1` through `9` to mute or unmute the input with that number in the
  list. On a French AZERTY keyboard, the unshifted keys `&é"'(-è_ç` do the same.
  Muted microphones also stop triggering desktop ducking.
- Press `a z e r t y u i o` for inputs 1 through 9 to fade out to mute or
  fade in to the configured gain over six seconds. Press the same letter
  during a fade to reverse it from the current level.
- Use the key pairs `qw sx dc fv gb hn j, k; l:` for inputs 1 through 9.
  The first key in each pair raises gain by 3 dB. The second lowers it by
  3 dB. Press a key repeatedly for larger adjustments.
- Press `!` to toggle desktop ducking. Turning it off lets the desktop level
  fade back to its configured gain.
- Press `*` to toggle the 200 Hz high-pass filter on all mic inputs. The
  header shows whether it is on or off.
- Press `p` to raise the ducking threshold by 3 dB, or `m` to lower it by
  3 dB. Raising the threshold makes ducking less sensitive.
- Press Ctrl+C to stop tuimix.

tuimix keeps its text logs when standard error is redirected or the terminal
type is `dumb`.

## Choose sources and levels

Use the PipeWire node names shown before the colon in `pw-link -o`.
Virtual sources can expose their capture channels as monitor ports and still
use their exact node names as inputs. A name
ending in `.monitor` can match a source with that exact name or the monitor
ports of the sink with the suffix removed. For another non-mic source, use
`music:SOURCE` to put it in the same music mix, for example
`music:music-player-source=0.5`.

```sh
./tuimix -o to-caller mic01-processed mic02-processed from-desktop.monitor=0.2
```

Gains default to unity. You can specify a non-negative linear multiplier
or a gain in dB. Positive dB values boost the input before speech detection,
ducking, and limiting. Use the input's dBFS meter to check the boosted level.

```sh
./tuimix mic01-processed=+12dB mic02-processed=+12dB from-desktop.monitor
```

Missing inputs contribute silence and are connected automatically when their
ports appear. tuimix also restores links removed during a device switch,
including the desktop monitor links removed by `snd`/`asnd`. Mono inputs go
to both channels, and stereo inputs preserve
left and right. For multichannel inputs tuimix selects front left and front
right when available.

Press `*` to enable the steep 200 Hz Butterworth high-pass on all mic inputs,
or run `./tuimix --mic-high-pass` to start with it enabled. It runs before
input gain, metering, and speech detection.
The desktop and other music inputs bypass the filter. The cutoff is −3 dB at
200 Hz, with progressively deeper cuts below it. tuimix leaves the filter off
by default.

## Which inputs trigger ducking?

tuimix uses the source name supplied for each input.

| Input name | Ducking behavior | Default inputs |
| --- | --- | --- |
| Plain names without a `.monitor` suffix | Feed the shared speech detector | `mic01-processed`, `mic02-processed` |
| Names ending in `.monitor` or prefixed with `music:` | Receive the same gain reduction on both channels | `from-desktop.monitor` |

Either microphone can turn down the desktop audio. With several monitor
inputs, the same detector turns all of them down together, by up to 16 dB.
A virtual mic such as `mic01-processed` can trigger ducking even when PipeWire
exposes its capture channel as a monitor port.

The detector measures the triggering inputs after their gain and volume
settings. The threshold starts at −33 dBFS. The ducking envelope has a 10 ms
attack, a 500 ms hold, and a 450 ms release time constant. The TUI's
**Desktop ducking** line shows the current reduction and threshold.

A sink monitor includes everything playing through that sink. To keep the
remote caller's voice out of the mix, play the call through a different sink.

## Monitor and output limiting

tuimix applies a −16 dBFS ceiling to the combined music inputs before
ducking. It applies the same reduction to both channels, holds the cut for
500 ms after a loud peak, then recovers with a 200 ms release time constant.
This monitor limiter adds no buffering.

A stereo-linked limiter caps the mixed output at −1 dBFS. Both channels
receive the same gain reduction during peaks. The limiter adds approximately
2 ms of lookahead and uses a 75 ms release time constant to bring the mix
smoothly back to full level.

## Check the result

```sh
wpctl status                 # Look for to-caller under Sources
pw-link -l                   # Check the links into to-caller
pw-record --target to-caller test.wav
```

Speak into the input microphones and play audio through the monitored sink.
Stop the recording with Ctrl+C and play it back with `pw-play test.wav`.
