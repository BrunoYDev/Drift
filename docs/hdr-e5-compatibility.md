# E5 — HDR10 compatibility catalog

HDR color buffers are linear Rec.2020 RGBA16F, absolute nits. Preview and scopes are tone-mapped SDR; they are not mastering instruments. No legacy color shader is implicitly executed on HDR data. SDR mode retains the upstream paths.

## Color effects

Five fixed, engine-owned effect implementations consume the resolved clip/lane parameters (including keyframes). Brightness is an additive offset in reference-white nits; contrast pivots around half reference white; gamma operates relative to reference white; saturation and grayscale use Rec.2020 luminance. Alpha is unchanged. Modified RGB is explicitly bounded to 0–10,000 nits (PQ range), never to SDR white. Neutral settings bypass the pass entirely. These are HDR adaptations, not pixel-identical to SDR effect math.

Unknown and downloaded video effect IDs are denied by default. Disabled effects are not rendered. Standalone adjustment layers are still unsupported; do not confuse clip effect lanes with canvas adjustment layers. Switching the project to SDR is explicit and undoable.

## Catalog by installed package type

Manifest inventory from the built-in packages in this branch. “SDR only” means the HDR path rejects the feature; it does not mean the package was removed or that every effect was individually visual-tested in SDR. Audio is independent of the color buffer; existing audio suite applies.


### Video effects (72)

| ID | Category | HDR compatibility |
|---|---|---|
| `adjust.brightness` | color | HDR adapted |
| `adjust.contrast` | color | HDR adapted |
| `adjust.gamma` | color | HDR adapted |
| `adjust.hue` | color | SDR only |
| `adjust.saturation` | color | HDR adapted |
| `adjust.temperature` | color | SDR only |
| `builtin.effects.audio_spectrum_bars` | artistic | SDR only |
| `builtin.effects.audio_waveform_line` | artistic | SDR only |
| `beat_shake` | impact | SDR only |
| `bling_sparkle` | dreamy | SDR only |
| `block_glitch` | glitch | SDR only |
| `bloom_glow` | dreamy | SDR only |
| `bokeh_dream` | dreamy | SDR only |
| `key.chroma` | background | SDR only |
| `chromatic_aberration` | glitch | SDR only |
| `cinematic_grade` | retro | SDR only |
| `color.grade` | color | SDR only |
| `depth.fog` | depth | SDR only |
| `depth.occlude` | depth | SDR only |
| `depth.focus` | depth | SDR only |
| `depth.relight` | depth | SDR only |
| `depth.view` | depth | SDR only |
| `digital_glitch` | glitch | SDR only |
| `droste_zoom` | glitch | SDR only |
| `duotone` | artistic | SDR only |
| `edge_neon` | dreamy | SDR only |
| `face_alien_head` | funny | SDR only |
| `face_big_eyes` | funny | SDR only |
| `face_fat_slim` | funny | SDR only |
| `face_fisheye` | funny | SDR only |
| `face_mesh_3d` | props | SDR only |
| `face_props` | props | SDR only |
| `face_retouch` | beauty | SDR only |
| `face_swap` | funny | SDR only |
| `face_swirl` | funny | SDR only |
| `face_wide_mouth` | funny | SDR only |
| `film_burn` | retro | SDR only |
| `film_grain` | color | SDR only |
| `builtin.effects.gaussian_blur` | dreamy | SDR only |
| `halation` | dreamy | SDR only |
| `halftone_comic` | artistic | SDR only |
| `kaleidoscope` | glitch | SDR only |
| `lens_flare` | dreamy | SDR only |
| `light_leak` | dreamy | SDR only |
| `lightning_sky` | dreamy | SDR only |
| `motion.blur` | impact | SDR only |
| `motion.smooth` | fix | SDR only |
| `motion_trail` | impact | SDR only |
| `oil_paint` | artistic | SDR only |
| `builtin.effects.privacy_blur` | privacy | SDR only |
| `rgb_split` | glitch | SDR only |
| `ripple_water` | glitch | SDR only |
| `scanline_glitch` | glitch | SDR only |
| `shockwave_pulse` | glitch | SDR only |
| `sketch_pencil` | artistic | SDR only |
| `spin_blur` | impact | SDR only |
| `star_filter` | dreamy | SDR only |
| `strobe_flash` | impact | SDR only |
| `stylize.bloom` | dreamy | SDR only |
| `stylize.blur` | dreamy | SDR only |
| `stylize.grayscale` | retro | HDR adapted |
| `stylize.outline` | artistic | SDR only |
| `stylize.pixelate` | privacy | SDR only |
| `stylize.ripple` | glitch | SDR only |
| `stylize.sepia` | retro | SDR only |
| `stylize.sharpen` | fix | SDR only |
| `stylize.vhs` | retro | SDR only |
| `stylize.vignette` | dreamy | SDR only |
| `super8_film` | retro | SDR only |
| `vhs_crt` | retro | SDR only |
| `wave_warp` | glitch | SDR only |
| `zoom_pulse` | impact | SDR only |

### Transitions (28)

| ID | Category | HDR compatibility |
|---|---|---|
| `analog_interference` | glitch | SDR only |
| `bubbling_dissolve` | liquid | SDR only |
| `cross_zoom_swirl` | cinematic | SDR only |
| `crossfade` | basic | HDR native |
| `dip` | basic | SDR only |
| `dip_white` | basic | SDR only |
| `honeycomb_hexagon` | geometric | SDR only |
| `ink_bleed` | liquid | SDR only |
| `kaleidoscope_spin` | cinematic | SDR only |
| `lens_flare_wipe` | cinematic | SDR only |
| `linear_blinds` | geometric | SDR only |
| `liquid_smudge` | liquid | SDR only |
| `luma_fade` | cinematic | SDR only |
| `matrix_rain` | glitch | SDR only |
| `particle_wind` | liquid | SDR only |
| `pixelate_matrix` | geometric | SDR only |
| `plasma_burn` | liquid | SDR only |
| `push_left` | basic | SDR only |
| `radial_zoom_blur` | cinematic | SDR only |
| `rgb_displacement` | glitch | SDR only |
| `triangle_mosaic` | geometric | SDR only |
| `vhs_scanline` | glitch | SDR only |
| `voronoi_shatter` | geometric | SDR only |
| `wipe_down` | basic | SDR only |
| `wipe_left` | basic | SDR only |
| `wipe_right` | basic | SDR only |
| `wipe_up` | basic | SDR only |
| `zoom_in` | basic | SDR only |

### Audio effects (31)

| ID | Category | HDR compatibility |
|---|---|---|
| `space.autopan` | space | Audio / unchanged |
| `space.chorus` | space | Audio / unchanged |
| `space.echo` | space | Audio / unchanged |
| `space.flanger` | space | Audio / unchanged |
| `space.phaser` | space | Audio / unchanged |
| `space.reverb` | space | Audio / unchanged |
| `space.slapback` | space | Audio / unchanged |
| `space.tremolo` | space | Audio / unchanged |
| `space.widen` | space | Audio / unchanged |
| `texture.bitcrush` | texture | Audio / unchanged |
| `texture.crystal` | texture | Audio / unchanged |
| `texture.eightbit` | texture | Audio / unchanged |
| `texture.tape` | texture | Audio / unchanged |
| `texture.vinyl` | texture | Audio / unchanged |
| `transmission.megaphone` | transmission | Audio / unchanged |
| `transmission.muffled` | transmission | Audio / unchanged |
| `transmission.telephone` | transmission | Audio / unchanged |
| `transmission.underwater` | transmission | Audio / unchanged |
| `transmission.walkie` | transmission | Audio / unchanged |
| `utility.compressor` | utility | Audio / unchanged |
| `utility.deesser` | utility | Audio / unchanged |
| `utility.eq` | utility | Audio / unchanged |
| `utility.gate` | utility | Audio / unchanged |
| `utility.leveler` | utility | Audio / unchanged |
| `utility.limiter` | utility | Audio / unchanged |
| `voice.alien` | voice | Audio / unchanged |
| `voice.chipmunk` | voice | Audio / unchanged |
| `voice.deep` | voice | Audio / unchanged |
| `voice.robot` | voice | Audio / unchanged |
| `voice.vader` | voice | Audio / unchanged |
| `voice.wobble` | voice | Audio / unchanged |

## Other editor paths

| Feature | HDR disposition |
|---|---|
| Clip transform, crop, opacity, text and subtitle | Supported from E3; float composition |
| Normal blend and crossfade | Supported from E3 |
| Standalone adjustment, advanced grade / LUT / curves / finishing | Blocked; use five basic clip effects or switch to SDR |
| Geometric masks, media masks, cutout, mask view | Blocked (no silent bypass) |
| 3D, depth, procedural, nested composites, non-normal blend, shader animation | Blocked |
| Scopes | Tone-mapped SDR preview; explicitly labeled, no PQ/nits mastering |
| Proxies | Existing HDR path bypasses proxies; original media decoded |
| Bakes | Existing HDR read bypass; new bake creation and queue explicitly blocked |
| Source Lab | Non-destructive trim/crop, annotations and audio unchanged; video rendered preview/re-encode/stream copy blocked in HDR projects pending metadata-safe implementation |
| Marketplace and add-ons | Catalog/services unchanged; installed unvalidated video shaders default to SDR-only |
| HDR export | E4 HEVC Main 10, validation rejects incompatible frame; no SDR fallback |

External packages may be updated; the fixed HDR effect allowlist is intentional. No claim of complete class-by-class HDR parity.
