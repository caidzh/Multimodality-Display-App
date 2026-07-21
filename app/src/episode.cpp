#include "mmd/episode.hpp"

#include "mmd/json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>

namespace mmd {
namespace {

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw EpisodeError("cannot open " + path.string());
  std::ostringstream contents;
  contents << input.rdbuf();
  if (!input.good() && !input.eof()) throw EpisodeError("cannot read " + path.string());
  return contents.str();
}

int CheckedInt(const json::Value& value, std::string_view name) {
  const auto number = value.AsInt();
  if (number < std::numeric_limits<int>::min() || number > std::numeric_limits<int>::max()) {
    throw EpisodeError(std::string(name) + " is outside the supported integer range");
  }
  return static_cast<int>(number);
}

bool IsBlank(std::string_view value) {
  return value.empty() || std::all_of(value.begin(), value.end(), [](char character) {
    return std::isspace(static_cast<unsigned char>(character)) != 0;
  });
}

const std::string& RequiredString(const json::Value& object, std::string_view key,
                                  std::string_view name) {
  const std::string& result = object.At(key).AsString();
  if (IsBlank(result)) throw EpisodeError(std::string(name) + " must be a non-empty string");
  return result;
}

bool IsAsciiAlphanumeric(char character) {
  const auto value = static_cast<unsigned char>(character);
  return (value >= static_cast<unsigned char>('A') && value <= static_cast<unsigned char>('Z')) ||
         (value >= static_cast<unsigned char>('a') && value <= static_cast<unsigned char>('z')) ||
         (value >= static_cast<unsigned char>('0') && value <= static_cast<unsigned char>('9'));
}

void ValidateEpisodeId(std::string_view episode_id) {
  if (episode_id.empty() || episode_id.size() > 128U || !IsAsciiAlphanumeric(episode_id.front())) {
    throw EpisodeError("episode_id must match [A-Za-z0-9][A-Za-z0-9._-]{0,127}");
  }
  for (char character : episode_id.substr(1U)) {
    if (!IsAsciiAlphanumeric(character) && character != '.' && character != '_' && character != '-') {
      throw EpisodeError("episode_id must match [A-Za-z0-9][A-Za-z0-9._-]{0,127}");
    }
  }
}

void ValidateTimelinePath(const std::filesystem::path& path) {
  const std::string portable_path = path.generic_string();
  if (portable_path.empty() || portable_path.front() == '/' ||
      portable_path.find("//") != std::string::npos) {
    throw EpisodeError("timeline_path must be a portable relative path");
  }
  if (path.extension() != ".jsonl") throw EpisodeError("timeline_path must name a .jsonl file");
  for (const auto& component : path) {
    const std::string text = component.string();
    if (text.empty() || text == "." || text == "..") {
      throw EpisodeError("timeline_path contains an unsafe path component");
    }
    if (!std::all_of(text.begin(), text.end(), [](char character) {
          return IsAsciiAlphanumeric(character) || character == '.' || character == '_' || character == '-';
        })) {
      throw EpisodeError("timeline_path contains characters outside [A-Za-z0-9._-/]");
    }
  }
}

std::string LowerAscii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](char character) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  });
  return value;
}

void ValidateVideoEncoding(const std::filesystem::path& path, std::string_view container,
                           std::string_view codec, std::string_view field_prefix) {
  if (container != "mp4" && container != "y4m") {
    throw EpisodeError(std::string(field_prefix) + " container must be mp4 or y4m");
  }
  if (container == "mp4" && codec != "h264" && codec != "avc1") {
    throw EpisodeError(std::string(field_prefix) + " MP4 must use H.264 (h264 or avc1)");
  }
  if (container == "y4m" && codec != "rawvideo") {
    throw EpisodeError(std::string(field_prefix) + " Y4M must use rawvideo");
  }
  if (LowerAscii(path.extension().string()) != "." + std::string(container)) {
    throw EpisodeError(std::string(field_prefix) + " path extension must match its container");
  }
}

bool IsWithin(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  auto root_it = root.begin();
  auto candidate_it = candidate.begin();
  while (root_it != root.end() && candidate_it != candidate.end()) {
    if (*root_it != *candidate_it) return false;
    ++root_it;
    ++candidate_it;
  }
  return root_it == root.end();
}

AnnotationPrimitive ParsePrimitive(std::string_view value) {
  if (value == "bbox") return AnnotationPrimitive::Bbox;
  if (value == "mask") return AnnotationPrimitive::Mask;
  if (value == "point") return AnnotationPrimitive::Point;
  if (value == "arrow") return AnnotationPrimitive::Arrow;
  if (value == "polyline") return AnnotationPrimitive::Polyline;
  if (value == "region") return AnnotationPrimitive::Region;
  if (value == "anchor") return AnnotationPrimitive::Anchor;
  throw EpisodeError("unsupported annotation primitive: " + std::string(value));
}

CoordinateSpace ParseCoordinateSpace(std::string_view value) {
  if (value == "video_uv") return CoordinateSpace::VideoUv;
  if (value == "video_pixel") return CoordinateSpace::VideoPixel;
  if (value == "view_space") return CoordinateSpace::ViewSpace;
  if (value == "world") return CoordinateSpace::World;
  throw EpisodeError("unsupported coordinate_space: " + std::string(value));
}

TextPresentation ParsePresentation(std::string_view value) {
  if (value == "visual") return TextPresentation::Visual;
  if (value == "speech") return TextPresentation::Speech;
  if (value == "both") return TextPresentation::Both;
  throw EpisodeError("unsupported text presentation: " + std::string(value));
}

void ValidateGeometry(const AnnotationPayload& annotation, int video_width, int video_height) {
  const auto& geometry = annotation.geometry;
  for (double coordinate : geometry) {
    if (!std::isfinite(coordinate)) throw EpisodeError("annotation geometry must be finite");
    if (annotation.coordinate_space == CoordinateSpace::VideoUv &&
        (coordinate < 0.0 || coordinate > 1.0)) {
      throw EpisodeError("video_uv coordinates must be normalized to [0, 1]");
    }
    if (annotation.coordinate_space == CoordinateSpace::VideoPixel && coordinate < 0.0) {
      throw EpisodeError("video_pixel coordinates cannot be negative");
    }
  }
  switch (annotation.primitive) {
    case AnnotationPrimitive::Bbox:
      if (geometry.size() != 4U || geometry[0] >= geometry[2] || geometry[1] >= geometry[3]) {
        throw EpisodeError("bbox geometry must be [x0,y0,x1,y1] with positive area");
      }
      break;
    case AnnotationPrimitive::Point:
    case AnnotationPrimitive::Anchor:
      if (geometry.size() != 2U && geometry.size() != 3U) {
        throw EpisodeError("point/anchor geometry must contain two or three coordinates");
      }
      break;
    case AnnotationPrimitive::Arrow:
      if (geometry.size() != 4U && geometry.size() != 6U) {
        throw EpisodeError("arrow geometry must contain two 2D or two 3D points");
      }
      break;
    case AnnotationPrimitive::Polyline:
    case AnnotationPrimitive::Region:
      if (geometry.size() < 4U || geometry.size() % 2U != 0U) {
        throw EpisodeError("polyline/region geometry must contain 2D point pairs");
      }
      break;
    case AnnotationPrimitive::Mask:
      if (!geometry.empty() && geometry.size() != 4U) {
        throw EpisodeError("mask geometry, when supplied, must be a four-coordinate extent");
      }
      break;
  }

  if (annotation.coordinate_space == CoordinateSpace::VideoPixel) {
    const auto validate_pair = [&](std::size_t offset) {
      if (geometry[offset] > static_cast<double>(video_width) ||
          geometry[offset + 1U] > static_cast<double>(video_height)) {
        throw EpisodeError("video_pixel x/y coordinates must be within the primary video dimensions");
      }
    };
    switch (annotation.primitive) {
      case AnnotationPrimitive::Point:
      case AnnotationPrimitive::Anchor:
        validate_pair(0U);
        break;
      case AnnotationPrimitive::Arrow:
        validate_pair(0U);
        validate_pair(geometry.size() == 4U ? 2U : 3U);
        break;
      case AnnotationPrimitive::Bbox:
      case AnnotationPrimitive::Polyline:
      case AnnotationPrimitive::Region:
      case AnnotationPrimitive::Mask:
        for (std::size_t offset = 0; offset + 1U < geometry.size(); offset += 2U) {
          validate_pair(offset);
        }
        break;
    }
  }
}

std::vector<double> ParseGeometry(const json::Value& value) {
  std::vector<double> result;
  result.reserve(value.AsArray().size());
  for (const auto& item : value.AsArray()) result.push_back(item.AsDouble());
  return result;
}

std::string OptionalString(const json::Value& object, std::string_view key) {
  if (const auto* value = object.Find(key)) return value->AsString();
  return {};
}

TimelineEvent ParseEvent(const json::Value& value, const std::filesystem::path& root,
                         Nanoseconds event_ingress_ns, int video_width, int video_height) {
  TimelineEvent event;
  event.event_ingress_ns = event_ingress_ns;
  event.schema_version = CheckedInt(value.At("schema_version"), "event schema_version");
  if (event.schema_version != 1) throw EpisodeError("event schema_version must be 1");
  event.event_id = RequiredString(value, "event_id", "event_id");
  event.trace_id = RequiredString(value, "trace_id", "trace_id");
  const std::string& type_string = value.At("type").AsString();
  const auto input_type = InputTypeFromString(type_string);
  if (!input_type) throw EpisodeError("unsupported input type: " + type_string);
  event.type = *input_type;
  event.role = RequiredString(value, "role", "event role");
  event.source_pts_ns = value.At("source_pts_ns").AsInt();
  event.duration_ns = value.At("duration_ns").AsInt();
  event.priority = CheckedInt(value.At("priority"), "event priority");
  if (event.source_pts_ns < 0 || event.duration_ns <= 0) {
    throw EpisodeError("event timestamps cannot be negative and durations must be positive");
  }
  if (event.source_pts_ns > std::numeric_limits<Nanoseconds>::max() - event.duration_ns) {
    throw EpisodeError("event time range overflows nanoseconds");
  }
  if (event.priority < 0) throw EpisodeError("event priority must be non-negative");

  const auto& payload = value.At("payload");
  switch (event.type) {
    case InputType::PrimaryVideo: {
      PrimaryVideoPayload result;
      result.asset_path = RequiredString(payload, "asset_path", "PRIMARY_VIDEO asset_path");
      result.media_role = RequiredString(payload, "media_role", "PRIMARY_VIDEO media_role");
      EpisodeLoader::ResolveAsset(root, result.asset_path);
      if (result.media_role != "egocentric_camera_input") {
        throw EpisodeError("PRIMARY_VIDEO media_role must be egocentric_camera_input");
      }
      event.payload = std::move(result);
      break;
    }
    case InputType::Annotation: {
      AnnotationPayload result;
      result.primitive = ParsePrimitive(payload.At("primitive").AsString());
      result.coordinate_space = ParseCoordinateSpace(payload.At("coordinate_space").AsString());
      result.geometry = ParseGeometry(payload.At("geometry"));
      result.label = RequiredString(payload, "label", "annotation label");
      const json::Value* mask = payload.Find("mask_path");
      if (!mask) mask = payload.Find("path");
      if (!mask) mask = payload.Find("asset_path");
      if (mask) {
        result.mask_path = std::filesystem::path(mask->AsString());
        EpisodeLoader::ResolveAsset(root, *result.mask_path);
      }
      ValidateGeometry(result, video_width, video_height);
      if (result.primitive == AnnotationPrimitive::Mask && !result.mask_path) {
        throw EpisodeError("mask annotation requires mask_path/path");
      }
      event.payload = std::move(result);
      break;
    }
    case InputType::Text: {
      TextPayload result;
      result.text = RequiredString(payload, "text", "text payload");
      result.presentation = ParsePresentation(payload.At("presentation").AsString());
      event.payload = std::move(result);
      break;
    }
    case InputType::Image: {
      ImagePayload result;
      result.path = RequiredString(payload, "path", "image path");
      result.format = RequiredString(payload, "format", "image format");
      result.placement = OptionalString(payload, "placement");
      if (result.format != "png" && result.format != "jpeg" && result.format != "webp") {
        throw EpisodeError("image format must be png, jpeg, or webp");
      }
      std::string extension = LowerAscii(result.path.extension().string());
      if (extension == ".jpg") extension = ".jpeg";
      if (extension != "." + result.format) {
        throw EpisodeError("image path extension must match image format");
      }
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
    case InputType::PromptVideo: {
      PromptVideoPayload result;
      result.path = RequiredString(payload, "path", "prompt video path");
      result.codec = RequiredString(payload, "codec", "prompt video codec");
      result.container = RequiredString(payload, "container", "prompt video container");
      result.placement = RequiredString(payload, "placement", "prompt video placement");
      result.audio_enabled = payload.At("audio_enabled").AsBool();
      ValidateVideoEncoding(result.path, result.container, result.codec, "prompt video");
      if (result.placement != "picture_in_picture") {
        throw EpisodeError("prompt video placement must be picture_in_picture");
      }
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
    case InputType::Audio: {
      AudioPayload result;
      result.path = RequiredString(payload, "path", "audio path");
      result.codec = RequiredString(payload, "codec", "audio codec");
      result.sample_rate_hz = CheckedInt(payload.At("sample_rate_hz"), "audio sample_rate_hz");
      result.channels = CheckedInt(payload.At("channels"), "audio channels");
      if (result.sample_rate_hz <= 0 || result.channels <= 0) throw EpisodeError("invalid audio sample rate or channel count");
      EpisodeLoader::ResolveAsset(root, result.path);
      event.payload = std::move(result);
      break;
    }
  }
  event.parse_done_ns = MonotonicNowNs();
  return event;
}

}  // namespace

std::filesystem::path EpisodeLoader::ResolveAsset(const std::filesystem::path& episode_root,
                                                  const std::filesystem::path& relative_path,
                                                  bool require_exists) {
  if (relative_path.empty() || relative_path.is_absolute() || relative_path.has_root_name()) {
    throw EpisodeError("asset path must be a non-empty relative path: " + relative_path.string());
  }
  if (relative_path.string().find('\\') != std::string::npos) {
    throw EpisodeError("asset path must use portable forward slashes: " + relative_path.string());
  }
  const std::string portable_path = relative_path.string();
  if (portable_path.find("//") != std::string::npos || portable_path.ends_with('/')) {
    throw EpisodeError("asset path contains an empty component: " + relative_path.string());
  }
  for (const auto& component : relative_path) {
    if (component == "." || component == "..") {
      throw EpisodeError("asset path contains an unsafe component: " + relative_path.string());
    }
  }
  std::error_code ec;
  const auto canonical_root = std::filesystem::weakly_canonical(episode_root, ec);
  if (ec) throw EpisodeError("cannot resolve episode root: " + episode_root.string());
  auto candidate = (canonical_root / relative_path).lexically_normal();
  if (!IsWithin(canonical_root, candidate)) throw EpisodeError("asset path escapes episode root: " + relative_path.string());
  if (require_exists && !std::filesystem::is_regular_file(candidate, ec)) {
    throw EpisodeError("missing episode asset: " + relative_path.string());
  }
  if (require_exists) {
    const auto canonical_candidate = std::filesystem::canonical(candidate, ec);
    if (ec || !IsWithin(canonical_root, canonical_candidate)) {
      throw EpisodeError("asset symlink escapes episode root: " + relative_path.string());
    }
    candidate = canonical_candidate;
  }
  return candidate;
}

Episode EpisodeLoader::Load(const std::filesystem::path& episode_root) const {
  try {
    std::error_code ec;
    if (!std::filesystem::is_directory(episode_root, ec)) {
      throw EpisodeError("episode root is not a directory: " + episode_root.string());
    }
    Episode episode;
    episode.root = std::filesystem::weakly_canonical(episode_root);
    const auto manifest_path = episode.root / "manifest.json";
    const auto document = json::Parse(ReadTextFile(manifest_path));

    EpisodeManifest& manifest = episode.manifest;
    manifest.schema_version = CheckedInt(document.At("schema_version"), "manifest schema_version");
    if (manifest.schema_version != 1) throw EpisodeError("manifest schema_version must be 1");
    manifest.episode_id = RequiredString(document, "episode_id", "episode_id");
    ValidateEpisodeId(manifest.episode_id);
    manifest.timeline_path = RequiredString(document, "timeline_path", "timeline_path");
    ValidateTimelinePath(manifest.timeline_path);

    const auto& provenance = document.At("provenance");
    const std::string& source_type = RequiredString(provenance, "source_type", "provenance.source_type");
    if (source_type != "synthetic" && source_type != "hd_epic_subset") {
      throw EpisodeError("provenance.source_type must be synthetic or hd_epic_subset");
    }
    const bool authentic = provenance.At("authentic_hd_epic_ground_truth").AsBool();
    (void)RequiredString(provenance, "description", "provenance.description");
    if (source_type == "synthetic" && authentic) {
      throw EpisodeError("synthetic provenance cannot claim authentic HD-EPIC ground truth");
    }

    constexpr std::array<InputType, 6> kProtocolTypes = {
        InputType::PrimaryVideo, InputType::Annotation, InputType::Text,
        InputType::Image, InputType::PromptVideo, InputType::Audio};
    const auto& declared_types = document.At("input_types").AsArray();
    if (declared_types.size() != kProtocolTypes.size()) {
      throw EpisodeError("manifest input_types must contain exactly the six protocol types in canonical order");
    }
    for (std::size_t index = 0; index < declared_types.size(); ++index) {
      const auto& item = declared_types[index];
      const auto type = InputTypeFromString(item.AsString());
      if (!type) throw EpisodeError("manifest contains an unsupported input type: " + item.AsString());
      if (*type != kProtocolTypes[index]) {
        throw EpisodeError("manifest input_types must contain exactly the six protocol types in canonical order");
      }
      manifest.input_types.push_back(*type);
    }

    const auto& video = document.At("primary_video");
    if (video.At("type").AsString() != "PRIMARY_VIDEO") throw EpisodeError("primary_video.type must be PRIMARY_VIDEO");
    auto& metadata = manifest.primary_video;
    metadata.role = RequiredString(video, "role", "primary video role");
    metadata.path = RequiredString(video, "path", "primary video path");
    metadata.container = RequiredString(video, "container", "primary video container");
    metadata.codec = RequiredString(video, "codec", "primary video codec");
    metadata.width = CheckedInt(video.At("width"), "primary video width");
    metadata.height = CheckedInt(video.At("height"), "primary video height");
    metadata.frame_rate = video.At("frame_rate").AsDouble();
    metadata.time_base = video.At("time_base").AsString();
    metadata.start_pts_ns = video.At("start_pts_ns").AsInt();
    metadata.duration_ns = video.At("duration_ns").AsInt();
    const auto& camera = video.At("camera_model");
    metadata.camera_model.projection = RequiredString(camera, "projection", "camera projection");
    metadata.camera_model.intrinsics_available = camera.At("intrinsics_available").AsBool();
    if (metadata.role != "egocentric_camera_input") throw EpisodeError("primary video role must be egocentric_camera_input");
    if (metadata.width <= 0 || metadata.height <= 0 || !std::isfinite(metadata.frame_rate) ||
        metadata.frame_rate <= 0.0 || metadata.frame_rate > 1'000'000'000.0) {
      throw EpisodeError("primary video dimensions must be positive and frame rate must be in (0, 1000000000]");
    }
    if (metadata.time_base != "1/1000000000") throw EpisodeError("primary video time_base must be 1/1000000000");
    if (metadata.start_pts_ns != 0 || metadata.duration_ns <= 0) {
      throw EpisodeError("primary video must start at episode PTS zero and have positive duration");
    }
    ValidateVideoEncoding(metadata.path, metadata.container, metadata.codec, "primary video");
    if (metadata.container == "y4m") {
      const auto width = static_cast<std::size_t>(metadata.width);
      const auto height = static_cast<std::size_t>(metadata.height);
      if (width > std::numeric_limits<std::size_t>::max() / height ||
          width * height > kMaxCpuFramePixels) {
        throw EpisodeError("primary Y4M dimensions exceed the CPU frame-pixel limit");
      }
    }
    if (metadata.camera_model.projection != "unknown" &&
        metadata.camera_model.projection != "pinhole" &&
        metadata.camera_model.projection != "unknown_or_pinhole") {
      throw EpisodeError("primary video camera projection is unsupported");
    }
    ResolveAsset(episode.root, metadata.path);

    const auto timeline_path = ResolveAsset(episode.root, manifest.timeline_path);
    std::ifstream timeline(timeline_path);
    if (!timeline) throw EpisodeError("cannot open timeline: " + timeline_path.string());
    std::string line;
    std::size_t line_number = 0;
    Nanoseconds last_pts = -1;
    std::set<std::string> event_ids;
    while (std::getline(timeline, line)) {
      ++line_number;
      if (line.find_first_not_of(" \t\r") == std::string::npos) {
        throw EpisodeError("timeline line " + std::to_string(line_number) + ": blank lines are not permitted");
      }
      try {
        const Nanoseconds event_ingress_ns = MonotonicNowNs();
        TimelineEvent event = ParseEvent(json::Parse(line), episode.root, event_ingress_ns,
                                         metadata.width, metadata.height);
        if (event.source_pts_ns < last_pts) throw EpisodeError("timeline events are not sorted by source_pts_ns");
        last_pts = event.source_pts_ns;
        if (!event_ids.insert(event.event_id).second) throw EpisodeError("duplicate event_id: " + event.event_id);
        if (event.end_pts_ns() > metadata.duration_ns) {
          throw EpisodeError("event extends beyond primary video duration: " + event.event_id);
        }
        episode.events.push_back(std::move(event));
      } catch (const std::exception& error) {
        throw EpisodeError("timeline line " + std::to_string(line_number) + ": " + error.what());
      }
    }
    if (!timeline.eof()) throw EpisodeError("error while reading timeline");
    if (episode.events.empty()) throw EpisodeError("timeline cannot be empty");

    std::vector<const TimelineEvent*> prompts;
    std::size_t primary_count = 0U;
    for (const auto& event : episode.events) {
      if (event.type == InputType::PromptVideo) prompts.push_back(&event);
      if (event.type != InputType::PrimaryVideo) continue;
      ++primary_count;
      const auto& primary = std::get<PrimaryVideoPayload>(event.payload);
      if (event.role != "egocentric_camera_input") {
        throw EpisodeError("PRIMARY_VIDEO event role must be egocentric_camera_input");
      }
      if (primary.asset_path != metadata.path) {
        throw EpisodeError("PRIMARY_VIDEO event asset_path must match primary_video.path");
      }
      if (event.source_pts_ns != metadata.start_pts_ns || event.duration_ns != metadata.duration_ns) {
        throw EpisodeError("PRIMARY_VIDEO event timing must match the manifest master timeline");
      }
    }
    if (primary_count != 1U) throw EpisodeError("timeline must contain exactly one PRIMARY_VIDEO event");
    for (std::size_t i = 0; i < prompts.size(); ++i) {
      for (std::size_t j = i + 1U; j < prompts.size(); ++j) {
        if (prompts[j]->source_pts_ns < prompts[i]->end_pts_ns() &&
            prompts[i]->source_pts_ns < prompts[j]->end_pts_ns()) {
          throw EpisodeError("at most one PromptVideo may be active at a time");
        }
      }
    }
    return episode;
  } catch (const EpisodeError&) {
    throw;
  } catch (const std::exception& error) {
    throw EpisodeError("invalid processed episode: " + std::string(error.what()));
  }
}

Nanoseconds SecondsToNanoseconds(double seconds) {
  constexpr double kMaxNanosecondsExclusive = 9'223'372'036'854'775'808.0;
  if (!std::isfinite(seconds) || seconds < 0.0 ||
      seconds * 1'000'000'000.0 >= kMaxNanosecondsExclusive) {
    throw std::invalid_argument("seconds cannot be represented as non-negative nanoseconds");
  }
  return static_cast<Nanoseconds>(std::llround(seconds * 1'000'000'000.0));
}

}  // namespace mmd
