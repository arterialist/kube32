#pragma once

#include "models/kube_models.hpp"

namespace kube32::models {

// Views into a manifest or a Node's status.images. Only explicitly
// embedded references require an entry in the firmware registry.
struct EmbeddedReference {
    std::string_view name;
    std::string_view digest;
    bool valid{true};

    EmbeddedReference() = default;
    explicit EmbeddedReference(std::string_view image);
    bool required() const { return !name.empty(); }
    bool pinned() const { return !digest.empty(); }
};

EmbeddedReference required_image(const JsonValue& pod);
enum class ImageMatch { Unknown, Available, Missing };
ImageMatch match_image(const EmbeddedReference& image, const JsonValue& node, size_t* bytes = nullptr);
uint64_t hash_images(uint64_t seed, const JsonValue* status);

} // namespace kube32::models
