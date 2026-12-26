# Audio

The Audio Visualizer module and depth inflation react to audio captured from the default output sink, not from a microphone.

## Capture

- Capture uses `parec` from `pipewire-pulse` against the monitor source `@DEFAULT_MONITOR@` (the default output sink). Override the device with the stack field `"audio_device": "<source>"` in the compiled spec / `stack.audio_device` in the GUI config, for example `"my_sink.monitor"`. A microphone source name only captures a microphone if you explicitly set it there.
- With capture on the default device, the engine checks the default output sink periodically (when `pactl` is available) and switches capture to the new sink. A custom `audio_device` is unaffected. Without `pactl`, capture keeps the initial default monitor until `parec` exits and retries.
- Capture runs only while an enabled module has an audio-sensitivity parameter above zero or a layer uses **Inflate**. When nothing needs audio the engine does not start `parec`.
- If the service starts before the audio server, capture retries every 2 seconds, logs the failure cause once per transition, and logs recovery when the stream is available. Silent capture without errors usually means the sink is not playing or the monitor device name differs.
- Audio values are zero when there is no capture; the visualizer becomes an exact pass-through in silence.

## Analysis

- The engine resamples the capture to 48 kHz, takes short FFT frames and maps energy into 64 log-spaced bands from 30 Hz to 16 kHz.
- Fast and slow smoothed versions of each band are kept for base effects and wave history. The slow envelope releases more slowly than the fast one and is used for wave afterimages.
- `level`, `bass`, `mid` and `treble` are the maxima of the fast bands in the full range and in the bass (<= 250 Hz), mid (<= 2 kHz) and treble (higher) regions.
- A recent-audio history ring stores the last ~3 seconds of the 64 fast/slow bands at 32 Hz for the wave afterimage. History counts as active only while it contains recent nonzero rows.
- Volume-independent spectral descriptors: region energy shares (bass/mid/treble), occupancy of the spectrum relative to its strongest band, and the centroid/spread/fullness scalars. These drive palette richness without changing with playback volume.

## Visualizer parameters

The module groups its controls in the editor under Sound, Colour, Reactions, Brightness and Waves.

| Group | Parameter | Range | Effect |
|---|---|---|---|
| Sound | Audio Sensitivity (`gain`) | 0-2 | Scales incoming audio before the visualizer. |
| Sound | Spectrum Layout (`layout`) | 0-3 | Mirrored with bass edges; mirrored with treble edges; linear bass left; linear bass right. |
| Colour | Bass / Mid / Treble Colour | `#rrggbb` | Three stops for the spectral palette. |
| Colour | Spectral Palette (`hue_shift`) | 0-2 | Weight of the palette grade over the base image. |
| Reactions | RGB Spread | 0-1 | How widely dense spectra expand from the stop colours toward full-hue RGB. |
| Reactions | Clean Fade | 0-1 | How much sparse/clean spectra fade toward the muted floor. |
| Reactions | Dynamic Saturation | 0-1 | How strongly musical dynamics drive saturation/richness. |
| Brightness | Base Brightness | 0.5-1.5 | Constant brightness multiplier. |
| Brightness | Dynamic Brightness (`depth`) | 0-1 | 0 = static brightness; 1 = full quiet-to-loud brightness swing. |
| Waves | Wave Streak (`streak`) | 0-1.13 | Maximum wave travel distance. |
| Waves | Spectrum Mapping (`spectrum`) | 0-2 | Bars source and scaling. |
| Waves | Trail | 0-2 | Length of the fading wave afterimage. |
| Waves | Chromatic Aberration (`chroma`) | 0-4 | R/B channel offset along the effect direction, capped in cells. |
| Waves | Threshold | 0-1 | Luma mask that gates wave emission. |

## Palette grade

- The three colour stops form a spatial field across the node: bass, mid and treble regions are selected by the band-share coordinate and interpolated in chroma space. Equal stops produce a uniform tint; the RGB spread remains independent of the stops.
- The palette is luma-preserving: chroma is fitted toward the gamut at the base pixel's luma, with dynamics pushing richness toward the gamut limit. Hue does not rotate, and brightness does not change when the grade is applied.
- Occupancy is a volume-independent measure of how many bands are active relative to the strongest band. Rich spectra use the full colour spread; sparse or near-silent spectra stay muted but retain the predominant colour family (a floor, not grey).
- **Spectral Palette** blends this grade over the base. The base image remains visible where the palette weight is low.
- **RGB Spread** expands the palette continuously from stop colours to full-hue RGB as spectral breadth grows. **Clean Fade** controls the sparse-spectrum fade, and **Dynamic Saturation** scales the loudness-to-saturation response.

## Dynamics

- A smoothed musical dynamics scalar `d` runs from 0 (ppp) to 1 (fff) with 0.5 as neutral. It follows a fast-attack/slower-release level envelope normalized against a 4-second sliding min/max window with a minimum span guard, so steady and quiet master levels settle near neutral instead of staying pinned.
- **Dynamic Brightness** is `1 + depth * (d - 0.5)`. Above 1.0x, brightness maps luma through a soft shoulder and scales chroma with luma before gamut fitting, so highlights do not clip to white and hue is preserved. `depth = 0` leaves brightness at 1.0.
- Dynamics also drive saturation and palette richness: quiet passages narrow to a muted predominant family, loud dense passages expand to saturated RGB.

## Presence envelope

- A smoothed audio presence signal gates the visualizer as one unit: a fast attack (about 50 ms) when audio starts, and a finite quadratic release (about 0.46 s to exact zero) when it stops.
- Presence (with wave history) scales the palette weight, the dynamic brightness excursion and the active path together. When it reaches exact zero and history is inactive, the visualizer returns the underlying image untouched.
- Wave emission is not multiplied by presence; waves fade out through their history trail after the sound stops.

## Layout and bars

- Spectrum bars draw the 64 log bands mapped across the axis perpendicular to the effect direction, relative to the active node (layer bounds or the global canvas).
- Layout 0 mirrors bass at the outer edges; layout 1 mirrors treble at the edges; layouts 2 and 3 run linearly left-to-right with bass left or bass right.
- Bars are computed on the cell grid and blended over the node.

## Compatibility

- The visualizer works in both layer and master scopes and uses the shared direction frame (see [effects.md](effects.md)).
- Capture and analysis are owned by the engine; the GUI's **Audio Visualizer** controls only set parameters in the stack spec. `asciiscape-doctor` reports `parec` availability, audio service units and capture processes.
