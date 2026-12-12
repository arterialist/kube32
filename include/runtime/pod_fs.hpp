#pragma once

// Pod storage: the host side of the k32_fs_* imports (see k32_app_abi.h).
//
// A pod with a volume claim (spec.volumes: persistentVolumeClaim, or
// kube32.io/sd for one that must be on the microSD card) owns one directory
// on the node's storage root, under <root>/kube32/volumes/ (see
// hal/node_storage.hpp). Every call checks the CapabilityFirewall, then runs
// plain POSIX file operations through the VFS (FATFS on the board, host
// directories in the simulator), so firmware and simulator share this code.

#include <cstdint>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <sys/types.h>

namespace kube32::runtime {

class PodFs {
public:
    static PodFs& instance();

    // All return a value >= 0 or a K32_ERR_* code from k32_app_abi.h.
    int32_t open(const std::string& pod_id, std::string_view path, uint32_t flags);
    int32_t read(const std::string& pod_id, int32_t fd, uint8_t* buf, uint32_t len);
    int32_t write(const std::string& pod_id, int32_t fd, const uint8_t* buf, uint32_t len);
    int32_t close(const std::string& pod_id, int32_t fd);
    int32_t size(const std::string& pod_id, int32_t fd);
    int32_t list(const std::string& pod_id, std::string_view dir, char* out, uint32_t cap);
    int32_t remove(const std::string& pod_id, std::string_view path);

    // Closes whatever the pod left open (container stop, restart, deploy).
    void release_pod(const std::string& pod_id);
    uint32_t open_count(const std::string& pod_id) const;
    // The pod's open descriptors and the path each was opened with
    std::vector<std::pair<int32_t, std::string>> open_files(const std::string& pod_id) const;

    // Checks a guest path: relative, no "..", no empty or "." components,
    // only [A-Za-z0-9._-] characters, at most K32_FS_MAX_PATH bytes. On
    // success `out` is the cleaned path ("" allowed only when allow_empty).
    static bool validate_relative_path(std::string_view path, bool allow_empty, std::string& out);

    // Absolute directory of a pod's volume, or "" without a claim, a storage
    // root, or the card a kube32.io/sd volume needs.
    std::string volume_root(const std::string& pod_id) const;

private:
    PodFs() = default;
    struct Slot {
        int host_fd{-1};
        bool readable{false};
        bool writable{false};
        bool append{false};
        std::string path;   // as the pod opened it
    };
    // One counter for all Pods consuming the same managed claim. The first
    // writer measures the persistent files. Later writes only charge growth.
    struct Usage {
        std::string root;
        uint64_t capacity{0};
        uint64_t used{0};
        bool measured{false};
        int32_t measure();
    };
    struct Table {
        Slot slots[4];
        std::shared_ptr<Usage> usage;
        bool dir_ready{false};
    };

    int32_t prepare_file(const Table& table, const std::string& rel, bool writing);
    // Returns 0 and the volume root, or K32_ERR_PERM / K32_ERR_NODEV.
    int32_t resolve_root(const std::string& pod_id, std::string& out_root, bool writing);
    static int32_t errno_to_k32(int err);
    // read()/write() of up to `len` bytes through stage_, a chunk at a time;
    // -1 with errno set when nothing moved and the call failed.
    ssize_t staged_read(int host_fd, uint8_t* buf, uint32_t len);
    ssize_t staged_write(int host_fd, const uint8_t* buf, uint32_t len);

    mutable std::mutex mutex_;
    std::map<std::string, Table> tables_;
    // Data moves between the file and guest memory through this word-aligned
    // buffer (used under mutex_). The SD card driver transfers sectors
    // straight into a word-aligned buffer; for any other address (guest
    // memory at an arbitrary offset) it allocates a sector bounce buffer on
    // every call.
    alignas(4) uint8_t stage_[512];
};

} // namespace kube32::runtime
