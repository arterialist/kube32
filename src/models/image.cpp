#include "models/image.hpp"

namespace kube32::models {
namespace {

bool consume(std::string_view& value, std::string_view prefix) {
    if (value.substr(0, prefix.size()) != prefix) return false;
    value.remove_prefix(prefix.size());
    return true;
}

} // namespace

EmbeddedReference::EmbeddedReference(std::string_view image) {
    consume(image, "wasm://");
    if (!consume(image, "embedded/")) return;
    const auto at = image.find('@');
    const auto tagged = image.substr(0, at);
    const auto colon = tagged.find(':');
    name = tagged.substr(0, colon);
    constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.";
    valid = !name.empty() && name.front() != '.' && name.find_first_not_of(allowed) == std::string_view::npos;
    if (colon != std::string_view::npos) {
        const auto tag = tagged.substr(colon + 1);
        valid = valid && !tag.empty() && tag.find_first_not_of(allowed) == std::string_view::npos;
    }
    if (at == std::string_view::npos) return;
    digest = image.substr(at + 1);
    valid = valid && consume(digest, "sha256:") && digest.size() == 64 &&
            digest.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

EmbeddedReference required_image(const JsonValue& pod) {
    const auto* spec = pod.get("spec");
    const auto* containers = spec ? spec->get("containers") : nullptr;
    if (!containers || containers->items().empty()) return {};
    const auto* ref = containers->items().front().get("image");
    if (!ref) return {};
    EmbeddedReference image(ref->string());
    if (image.required() && image.valid && !image.pinned()) {
        const auto* meta = pod.get("metadata");
        const auto* a = meta ? meta->get("annotations") : nullptr;
        // Older manifests may include inline bytes as a fallback when
        // the board does not carry the named module.
        if (a && (a->get("kube32.io/wasm-base64") || a->get("kube32.io/wasm-sha256"))) return {};
    }
    return image;
}

ImageMatch match_image(const EmbeddedReference& image, const JsonValue& node, size_t* bytes) {
    if (bytes) *bytes = 0;
    if (!image.valid) return ImageMatch::Missing;
    if (!image.required()) return ImageMatch::Unknown;
    const auto* status = node.get("status");
    const auto* images = status ? status->get("images") : nullptr;
    // Older kubelets looked up by name and discarded a digest. They may
    // still run unpinned references, but cannot honor pinned ones.
    if (!images || !images->is_array()) return image.pinned() ? ImageMatch::Missing : ImageMatch::Unknown;
    for (const auto& entry : images->items()) {
        const auto* names = entry.get("names");
        if (!names) continue;
        for (const auto& n : names->items()) {
            EmbeddedReference found(n.string());
            if (!found.valid || found.name != image.name || (image.pinned() && image.digest != found.digest)) continue;
            const auto size = entry.get_int("sizeBytes");
            // Bound arithmetic in the 32-bit board memory estimator.
            if (size < 0 || size > 32 * 1024 * 1024) continue;
            if (bytes) *bytes = static_cast<size_t>(size);
            return ImageMatch::Available;
        }
    }
    return ImageMatch::Missing;
}

// Watch filters and flash persistence evaluate every heartbeat. Hash
// names directly so neither needs a second copy of the full inventory.
uint64_t hash_images(uint64_t seed, const JsonValue* status) {
    const auto* images = status ? status->get("images") : nullptr;
    if (!images || !images->is_array()) return seed;
    auto mix = [&seed](uint64_t value) { seed = (seed ^ value) * 1099511628211ULL; };
    mix(images->items().size());
    for (const auto& entry : images->items()) {
        mix(static_cast<uint64_t>(entry.get_int("sizeBytes")));
        if (const auto* names = entry.get("names")) {
            for (const auto& name : names->items()) {
                for (unsigned char c : name.string()) mix(c);
                mix(0xff);
            }
        }
    }
    return seed;
}

} // namespace kube32::models
