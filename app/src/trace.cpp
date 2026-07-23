#include "mmd/trace.hpp"

#include "mmd/json.hpp"

#include <sstream>
#include <stdexcept>

namespace mmd {

TraceLogger::TraceLogger(const std::filesystem::path& output_path) : path_(output_path) {
  if (output_path.empty()) throw std::invalid_argument("trace output path cannot be empty");
  if (!output_path.parent_path().empty()) std::filesystem::create_directories(output_path.parent_path());
  output_.open(output_path, std::ios::binary | std::ios::trunc);
  if (!output_) throw std::runtime_error("cannot open trace output: " + output_path.string());
}

TraceLogger::~TraceLogger() { Flush(); }

std::string TraceLogger::OptionalNumber(std::optional<Nanoseconds> value) {
  return value ? std::to_string(*value) : "null";
}

void TraceLogger::WriteLine(std::string line) {
  std::lock_guard lock(mutex_);
  output_ << line << '\n';
  if (!output_) throw std::runtime_error("failed to write trace output");
  ++records_written_;
}

void TraceLogger::RecordFrame(const VideoFrame& frame, Nanoseconds master_pts_ns,
                              Nanoseconds selected_ns,
                              const RenderResult& render, std::string_view backend) {
  const bool decoded_pixels = frame.pixel_format == PixelFormat::Rgba8 ||
                              frame.pixel_format == PixelFormat::Yuv420p;
  const bool decode_modeled = frame.pixel_format == PixelFormat::EncodedBytes;
  std::ostringstream line;
  line << "{\"record_type\":\"primary_video_frame\",\"backend\":\"" << json::Escape(backend)
       << "\",\"frame_id\":" << frame.frame_id << ",\"source_pts_ns\":" << frame.source_pts_ns
       << ",\"master_pts_ns\":" << master_pts_ns
       << ",\"presented\":" << (render.presented ? "true" : "false")
       << ",\"decoded_pixels\":" << (decoded_pixels ? "true" : "false")
       << ",\"decode_modeled\":" << (decode_modeled ? "true" : "false")
       << ",\"t_packet_ingress_ns\":"
       << OptionalNumber(frame.packet_ingress_ns > 0
                             ? std::optional<Nanoseconds>{frame.packet_ingress_ns}
                             : std::nullopt)
       << ",\"t_decode_start_ns\":"
       << OptionalNumber(frame.decode_start_ns > 0
                             ? std::optional<Nanoseconds>{frame.decode_start_ns}
                             : std::nullopt)
       << ",\"t_decode_done_ns\":" << frame.decode_done_ns
       << ",\"t_frame_queue_enter_ns\":" << frame.frame_queue_enter_ns
       << ",\"t_frame_selected_ns\":" << selected_ns
       << ",\"t_gpu_upload_start_ns\":" << OptionalNumber(render.gpu_upload_start_ns)
       << ",\"t_gpu_ready_ns\":" << OptionalNumber(render.gpu_ready_ns)
       << ",\"t_render_start_ns\":" << render.render_start_ns
       << ",\"t_render_done_ns\":" << render.render_done_ns
       << ",\"t_xr_submit_ns\":" << OptionalNumber(render.xr_submit_ns)
       << ",\"t_runtime_or_present_ns\":" << OptionalNumber(render.runtime_or_present_ns)
       << ",\"tracking_anchors_inside_bbox\":"
       << render.tracked_anchors_inside_bbox
       << ",\"tracking_anchors_outside_bbox\":"
       << render.tracked_anchors_outside_bbox << '}';
  WriteLine(line.str());
}

void TraceLogger::RecordEvent(const TimelineEvent& event, const EventTraceTimes& times,
                              std::string_view backend) {
  std::ostringstream line;
  line << "{\"record_type\":\"multimodal_event\",\"backend\":\"" << json::Escape(backend)
       << "\",\"event_id\":\"" << json::Escape(event.event_id) << "\",\"trace_id\":\""
       << json::Escape(event.trace_id) << "\",\"input_type\":\"" << ToString(event.type)
       << "\",\"source_pts_ns\":" << event.source_pts_ns
       << ",\"t_event_ingress_ns\":" << event.event_ingress_ns
       << ",\"t_parse_done_ns\":" << event.parse_done_ns
       << ",\"t_asset_decode_start_ns\":" << OptionalNumber(times.asset_decode_start_ns)
       << ",\"t_asset_decode_done_ns\":" << OptionalNumber(times.asset_decode_done_ns)
       << ",\"t_cpu_ready_ns\":" << OptionalNumber(times.cpu_ready_ns)
       << ",\"t_gpu_upload_start_ns\":" << OptionalNumber(times.gpu_upload_start_ns)
       << ",\"t_gpu_ready_ns\":" << OptionalNumber(times.gpu_ready_ns)
       << ",\"t_render_start_ns\":" << OptionalNumber(times.render_start_ns)
       << ",\"t_render_done_ns\":" << OptionalNumber(times.render_done_ns)
       << ",\"t_xr_submit_ns\":" << OptionalNumber(times.xr_submit_ns)
       << ",\"t_runtime_or_present_ns\":"
       << OptionalNumber(times.runtime_or_present_ns) << '}';
  WriteLine(line.str());
}

void TraceLogger::RecordAudio(const TimelineEvent& event, const AudioQueueResult& result,
                              std::string_view backend) {
  std::ostringstream line;
  line << "{\"record_type\":\"audio_event\",\"backend\":\"" << json::Escape(backend)
       << "\",\"event_id\":\"" << json::Escape(event.event_id)
       << "\",\"source_pts_ns\":" << event.source_pts_ns
       << ",\"t_audio_ingress_ns\":" << result.audio_ingress_ns
       << ",\"t_audio_decode_start_ns\":" << OptionalNumber(result.decode_start_ns)
       << ",\"t_audio_decode_done_ns\":" << OptionalNumber(result.decode_done_ns)
       << ",\"t_audio_queue_ns\":" << result.queue_insert_ns
       << ",\"t_audio_callback_ns\":" << OptionalNumber(result.first_callback_ns)
       << ",\"audio_callback_simulated\":"
       << (result.first_callback_simulated ? "true" : "false")
       << ",\"bytes_inspected\":" << result.bytes_inspected << '}';
  WriteLine(line.str());
}

void TraceLogger::Flush() {
  std::lock_guard lock(mutex_);
  if (output_.is_open()) output_.flush();
}

}  // namespace mmd
