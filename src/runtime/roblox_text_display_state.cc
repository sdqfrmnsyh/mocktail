#include "runtime/roblox_text_display_state.h"

#include <utf8proc.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

namespace mocktail {
namespace runtime {
namespace {

constexpr char kPasswordBullet[] = "\xE2\x80\xA2";

void SecureClear(std::string* value) {
  if (value == nullptr) {
    return;
  }
  volatile char* bytes = value->empty() ? nullptr : value->data();
  for (std::size_t index = 0; index < value->size(); ++index) {
    bytes[index] = 0;
  }
  value->clear();
}

// One-pass UTF-8 scan that records every byte offset the caller asked for in
// a single decode walk. Replaces one ValidateAndCountUtf8() call plus three
// Utf8ByteForUtf16Cursor() calls, each of which used to decode the same
// prefix from offset 0. On typical TextBox content the scan reduces total
// decoded bytes per keystroke by ~4x, which matters because this path runs on
// every keystroke in the focused editor.
//
// When `count_codepoints` is false (non-password fields), the scan stops as
// soon as all three target positions are recorded, which turns the cost into
// O(cursor position) instead of O(text length). Password masking needs the
// full codepoint count, so that mode always walks the entire string.
struct TextScan {
  bool valid = false;
  std::size_t codepoint_count = 0;
  std::size_t caret_byte = 0;
  std::size_t codepoints_before_caret = 0;
  std::size_t selection_begin_byte = 0;
  std::size_t codepoints_before_selection_begin = 0;
  std::size_t selection_end_byte = 0;
  std::size_t codepoints_before_selection_end = 0;
};

TextScan ScanUtf8(const char* text, std::size_t size,
                  int32_t cursor_utf16,
                  int32_t selection_begin_utf16,
                  int32_t selection_end_utf16,
                  bool count_codepoints) {
  TextScan result;
  const int32_t target_caret = cursor_utf16 > 0 ? cursor_utf16 : 0;
  const int32_t target_begin =
      selection_begin_utf16 > 0 ? selection_begin_utf16 : 0;
  const int32_t target_end =
      selection_end_utf16 > 0 ? selection_end_utf16 : 0;

  bool caret_recorded = false;
  bool begin_recorded = false;
  bool end_recorded = false;
  // Position 0 is a valid boundary for any target that is already 0.
  if (target_caret == 0) {
    caret_recorded = true;
  }
  if (target_begin == 0) {
    begin_recorded = true;
  }
  if (target_end == 0) {
    end_recorded = true;
  }

  std::size_t offset = 0;
  int32_t utf16_units = 0;
  std::size_t codepoints = 0;
  while (offset < size) {
    utf8proc_int32_t codepoint = 0;
    const utf8proc_ssize_t count = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text + offset),
        static_cast<utf8proc_ssize_t>(size - offset), &codepoint);
    if (count <= 0) {
      return result;  // valid stays false
    }
    const int32_t units = codepoint > 0xFFFF ? 2 : 1;
    // Record any pending target before advancing past this codepoint, so a
    // target that lands inside a surrogate pair resolves to the byte offset
    // *before* that codepoint (matching the previous per-target helper).
    if (!caret_recorded && utf16_units + units > target_caret) {
      result.caret_byte = offset;
      result.codepoints_before_caret = codepoints;
      caret_recorded = true;
    }
    if (!begin_recorded && utf16_units + units > target_begin) {
      result.selection_begin_byte = offset;
      result.codepoints_before_selection_begin = codepoints;
      begin_recorded = true;
    }
    if (!end_recorded && utf16_units + units > target_end) {
      result.selection_end_byte = offset;
      result.codepoints_before_selection_end = codepoints;
      end_recorded = true;
    }
    offset += static_cast<std::size_t>(count);
    utf16_units += units;
    ++codepoints;
    if (!count_codepoints && caret_recorded && begin_recorded &&
        end_recorded) {
      break;
    }
  }
  result.codepoint_count = codepoints;
  // Any target that was never recorded is beyond the text; clamp to end.
  if (!caret_recorded) {
    result.caret_byte = size;
    result.codepoints_before_caret = codepoints;
  }
  if (!begin_recorded) {
    result.selection_begin_byte = size;
    result.codepoints_before_selection_begin = codepoints;
  }
  if (!end_recorded) {
    result.selection_end_byte = size;
    result.codepoints_before_selection_end = codepoints;
  }
  result.valid = true;
  return result;
}

bool NativeGeometryIntersectsViewport(
    const RobloxTextDisplayUpdate& update,
    const RobloxTextOverlayViewport& viewport) {
  if (!viewport.valid() || update.area_width <= 0 ||
      update.area_height <= 0) {
    return false;
  }
  const int64_t right = static_cast<int64_t>(update.area_x) +
                        static_cast<int64_t>(update.area_width);
  const int64_t bottom = static_cast<int64_t>(update.area_y) +
                         static_cast<int64_t>(update.area_height);
  return right > 0 && bottom > 0 &&
         update.area_x < viewport.coordinate_width() &&
         update.area_y < viewport.coordinate_height();
}

}  // namespace

int RobloxTextOverlayViewport::coordinate_width() const {
  return valid() ? static_cast<int>(
                       std::lround(static_cast<float>(width) / density_scale))
                 : 0;
}

int RobloxTextOverlayViewport::coordinate_height() const {
  return valid() ? static_cast<int>(
                       std::lround(static_cast<float>(height) / density_scale))
                 : 0;
}

RobloxTextOverlayPresentation::~RobloxTextOverlayPresentation() {
  ClearSensitive();
}

RobloxTextOverlayPresentation::RobloxTextOverlayPresentation(
    RobloxTextOverlayPresentation&& other)
    : visible(other.visible),
      generation(other.generation),
      geometry(other.geometry),
      font_size(other.font_size),
      multiline(other.multiline),
      x_alignment(other.x_alignment),
      y_alignment(other.y_alignment),
      text_color(other.text_color),
      font(other.font),
      text_input_type(other.text_input_type),
      text_wrapped(other.text_wrapped),
      display_utf8(other.display_utf8),
      caret_utf8_byte(other.caret_utf8_byte),
      selection_begin_utf8_byte(other.selection_begin_utf8_byte),
      selection_end_utf8_byte(other.selection_end_utf8_byte) {
  other.ClearSensitive();
}

RobloxTextOverlayPresentation& RobloxTextOverlayPresentation::operator=(
    RobloxTextOverlayPresentation&& other) {
  if (this == &other) {
    return *this;
  }
  ClearSensitive();
  visible = other.visible;
  generation = other.generation;
  geometry = other.geometry;
  font_size = other.font_size;
  multiline = other.multiline;
  x_alignment = other.x_alignment;
  y_alignment = other.y_alignment;
  text_color = other.text_color;
  font = other.font;
  text_input_type = other.text_input_type;
  text_wrapped = other.text_wrapped;
  display_utf8 = other.display_utf8;
  caret_utf8_byte = other.caret_utf8_byte;
  selection_begin_utf8_byte = other.selection_begin_utf8_byte;
  selection_end_utf8_byte = other.selection_end_utf8_byte;
  other.ClearSensitive();
  return *this;
}

void RobloxTextOverlayPresentation::ClearSensitive() {
  SecureClear(&display_utf8);
  visible = false;
  generation = 0;
  geometry = {};
  font_size = 0.0F;
  multiline = false;
  x_alignment = 0;
  y_alignment = 1;
  text_color = 0;
  font = 0;
  text_input_type = 0;
  text_wrapped = false;
  caret_utf8_byte = 0;
  selection_begin_utf8_byte = 0;
  selection_end_utf8_byte = 0;
}

bool IsRobloxPasswordTextInputType(int32_t text_input_type) {
  return text_input_type == 5 || text_input_type == 9 || text_input_type == 10;
}

RobloxTextOverlayGeometry ResolveRobloxTextOverlayGeometry(
    const RobloxTextDisplayUpdate& update,
    const RobloxTextOverlayViewport& viewport) {
  if (!NativeGeometryIntersectsViewport(update, viewport)) {
    // A guessed bottom-screen editor is visibly detached from Roblox's
    // TextBox. Missing native geometry stays fail-closed until a later focus
    // snapshot supplies a real rectangle.
    return {};
  }

  // Keep the native rectangle intact. The compositor clips its destination
  // against the swapchain and advances the source rectangle by the matching
  // amount. Cropping here would shrink the layout box and incorrectly
  // re-align text that is only partially outside the viewport.
  return {update.area_x, update.area_y, update.area_width, update.area_height,
          false};
}

Status BuildRobloxTextOverlayPresentation(
    const RobloxTextDisplayUpdate& update,
    const RobloxTextOverlayViewport& viewport,
    RobloxTextOverlayPresentation* presentation) {
  if (presentation == nullptr) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay presentation output is required");
  }
  if (update.generation == 0) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay generation must be nonzero");
  }
  if (!viewport.valid()) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay viewport must be positive");
  }
  if (update.utf8_size != 0 && update.utf8 == nullptr) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay UTF-8 buffer is unavailable");
  }
  const char* text = update.utf8 != nullptr ? update.utf8 : "";
  const bool password = IsRobloxPasswordTextInputType(update.text_input_type);
  const TextScan scan =
      ScanUtf8(text, update.utf8_size, update.cursor_utf16,
               update.selection_begin_utf16, update.selection_end_utf16,
               /*count_codepoints=*/password);
  if (!scan.valid) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay received invalid UTF-8");
  }

  RobloxTextOverlayPresentation candidate;
  candidate.visible = true;
  candidate.generation = update.generation;
  candidate.geometry = ResolveRobloxTextOverlayGeometry(update, viewport);
  candidate.font_size = update.font_size;
  candidate.multiline = update.multiline;
  candidate.x_alignment = update.x_alignment;
  candidate.y_alignment = update.y_alignment;
  candidate.text_color = update.text_color;
  candidate.font = update.font;
  candidate.text_input_type = update.text_input_type;
  candidate.text_wrapped = update.text_wrapped;

  if (password) {
    if (scan.codepoint_count > std::numeric_limits<std::size_t>::max() /
                                  (sizeof(kPasswordBullet) - 1)) {
      return Status::Error(StatusCode::kUnavailable,
                           "text overlay password mask is too large");
    }
    candidate.display_utf8.reserve(scan.codepoint_count *
                                   (sizeof(kPasswordBullet) - 1));
    for (std::size_t index = 0; index < scan.codepoint_count; ++index) {
      candidate.display_utf8.append(kPasswordBullet,
                                    sizeof(kPasswordBullet) - 1);
    }
    candidate.caret_utf8_byte =
        scan.codepoints_before_caret * (sizeof(kPasswordBullet) - 1);
    candidate.selection_begin_utf8_byte =
        std::min(scan.codepoints_before_selection_begin,
                 scan.codepoints_before_selection_end) *
        (sizeof(kPasswordBullet) - 1);
    candidate.selection_end_utf8_byte =
        std::max(scan.codepoints_before_selection_begin,
                 scan.codepoints_before_selection_end) *
        (sizeof(kPasswordBullet) - 1);
  } else {
    candidate.display_utf8.assign(text, update.utf8_size);
    candidate.caret_utf8_byte = scan.caret_byte;
    candidate.selection_begin_utf8_byte =
        std::min(scan.selection_begin_byte, scan.selection_end_byte);
    candidate.selection_end_utf8_byte =
        std::max(scan.selection_begin_byte, scan.selection_end_byte);
  }

  *presentation = std::move(candidate);
  return Status::Ok();
}

Status RobloxTextDisplayState::Apply(const RobloxTextDisplayUpdate& update,
                                     const RobloxTextOverlayViewport& viewport,
                                     bool* changed) {
  if (changed == nullptr) {
    return Status::Error(StatusCode::kInvalidArgument,
                         "text overlay changed output is required");
  }
  *changed = false;

  if (update.event == RobloxTextDisplayEvent::kHide) {
    if (!presentation_.visible ||
        update.generation != presentation_.generation) {
      return Status::Ok();
    }
    presentation_.ClearSensitive();
    *changed = true;
    return Status::Ok();
  }

  if (update.event == RobloxTextDisplayEvent::kUpdate &&
      (!presentation_.visible ||
       update.generation != presentation_.generation)) {
    return Status::Ok();
  }
  if (update.event == RobloxTextDisplayEvent::kShow && presentation_.visible &&
      update.generation < presentation_.generation) {
    return Status::Ok();
  }

  RobloxTextOverlayPresentation candidate;
  Status status =
      BuildRobloxTextOverlayPresentation(update, viewport, &candidate);
  if (!status.ok()) {
    return status;
  }
  presentation_ = std::move(candidate);
  *changed = true;
  return Status::Ok();
}

void RobloxTextDisplayState::Reset() { presentation_.ClearSensitive(); }

}  // namespace runtime
}  // namespace mocktail
