# Latency and trace semantics

## Clock domains

Two clocks are recorded and must not be subtracted from one another:

- `source_pts_ns` is a normalized media coordinate whose zero is primary-video
  start.
- `t_*` fields are observations from a monotonic host clock in nanoseconds.

Wall-clock time can be session metadata, but it is not used for stage latency.

## Primary-video start point

For prerecorded replay, latency begins when an encoded packet becomes available
to application code (`t_packet_ingress`). If a source provides decoded frames,
it begins when that frame becomes available. This is a software/file-ingress
boundary, not physical capture.

| Field | Observation |
|---|---|
| `t_packet_ingress` | encoded packet becomes application-visible |
| `t_decode_start` | decoder begins work |
| `t_decode_done` | decoded frame is available |
| `t_frame_queue_enter` | decoded frame enters its queue |
| `t_frame_selected` | synchronizer selects the frame |
| `t_gpu_upload_start` | upload/import begins, if applicable |
| `t_gpu_ready` | image is renderer-usable |
| `t_render_start`, `t_render_done` | application composition interval |
| `t_xr_submit` | documented application `xrEndFrame` submission point |
| `t_runtime_or_present` | runtime/present observation, only if exposed |

The asynchronous desktop Vulkan backend records upload start and present-call
observations but leaves `t_gpu_ready` null. Its slot fence is observed only on a
later reuse or shutdown, after the original frame record has already been
written; that delayed observation is not reassigned to another frame.

Packet-to-frame relationships can be many-to-one or one-to-many. Trace ids must
preserve that relationship instead of assigning a misleading timestamp.
In the FFmpeg branch, packet PTS/DTS and decoded best-effort PTS are normalized
from the stream time base to the episode's integer-nanosecond domain. A decode
call may return an empty batch while B-frames are delayed, and EOF drain may
produce frames after the final encoded packet has been submitted. Packet
ingress/decode-start observations are associated with a decoded frame only when
FFmpeg exposes a trustworthy matching presentation timestamp; a later packet's
observation must not be borrowed for an earlier delayed frame.

## Event and audio observations

Visual/multimodal events support `t_event_ingress`, `t_parse_done`,
`t_asset_decode_start`, `t_asset_decode_done`, `t_cpu_ready`, GPU/render stages,
and `t_xr_submit`. Parsing can occur well before the event becomes active;
readiness latency and scheduling wait must be reported separately.

Audio supports `t_audio_ingress`, `t_audio_decode_start`, `t_audio_decode_done`,
`t_audio_queue`, and `t_audio_callback`. The callback means the backend first
consumes the buffer; it is not the time sound leaves a speaker. Physical output
latency requires calibrated loopback. Mock records set
`audio_callback_simulated=true`; that timestamp describes only the software
simulation and must be excluded from hardware/device latency aggregates.

## Derived metrics

Derive a metric only when both endpoints exist on the same monotonic clock:

```text
file_ingress_to_decoded_frame = t_decode_done - t_packet_ingress
file_ingress_to_xr_submit     = t_xr_submit - t_packet_ingress
event_ingress_to_xr_submit    = t_xr_submit - t_event_ingress
application_to_runtime        = t_runtime_or_present - t_xr_submit
input_to_audio_buffer         = t_audio_callback - t_audio_ingress
```

Name `application_to_runtime` more specifically when the signal is known. It
must not be called compositor/display latency unless the endpoint represents
that stage. Aggregate output should report count, missing count, median and tail
percentiles plus replay mode, build, host, decoder/backend, and runtime.

## Missing values and exclusions

Unsupported fields stay omitted or JSON `null`. Never fill them with adjacent
times, PTS, zero, a refresh estimate, or a simulated callback. The mock backend
can emit explicitly simulated state transitions, but not relabel them as GPU,
runtime, presentation, or hardware observations.

Version 1 cannot measure camera exposure, rolling shutter, sensor readout, ISP,
camera driver, Android buffer import, physical input-to-photon, compositor
scan-out without an external method, or physical audio output without loopback.
WSL2 software rendering and a simulated HMD are not Android/headset performance
evidence.
