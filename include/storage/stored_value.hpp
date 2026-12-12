#pragma once

#include <memory>
#include <string>

namespace kube32::storage {

// One immutable object per revision. The index, replay log and readers
// can share the bytes without keeping an entire tree or event alive.
using StoredValue = std::shared_ptr<const std::string>;

// A flash-only value has no resident payload.
inline const std::string& value_text(const StoredValue& value) {
    static const std::string empty;
    return value ? *value : empty;
}

} // namespace kube32::storage
