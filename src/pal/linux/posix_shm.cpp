// POSIX shared memory (spec 3.2.2). /dev/shm is shared by all users, so the name ends in the user
// ID and another user's object is refused.

#include "shm_mapping.hpp"

#include <cerrno>
#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace am::pal {
namespace {

std::error_code os_error(int err) noexcept { return {err, std::system_category()}; }

std::error_code invalid_argument() noexcept {
    return std::make_error_code(std::errc::invalid_argument);
}

bool is_valid_name(std::string_view name) noexcept {
    return !name.empty() && name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos;
}

std::string posix_name(std::string_view name) {
    std::string path = "/";
    path += name;
    path += '.';
    path += std::to_string(::geteuid());
    return path;
}

std::expected<std::size_t, std::error_code> check_owner(int fd) noexcept {
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        return std::unexpected(os_error(errno));
    }
    if (st.st_uid != ::geteuid()) {
        return std::unexpected(std::make_error_code(std::errc::permission_denied));
    }
    return static_cast<std::size_t>(st.st_size);
}

} // namespace

std::expected<ShmMapping, std::error_code> ShmMapping::create(std::string_view name,
                                                              std::size_t size) noexcept {
    if (!is_valid_name(name) || size == 0) {
        return std::unexpected(invalid_argument());
    }
    std::string path = posix_name(name);

    // Reuses a crashed daemon's object. O_CLOEXEC because the browser spawns processes.
    const int fd = ::shm_open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        return std::unexpected(os_error(errno));
    }
    if (auto owner = check_owner(fd); !owner) {
        ::close(fd);
        return std::unexpected(owner.error());
    }

    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        const int err = errno;
        ::close(fd);
        return std::unexpected(os_error(err));
    }

    void* data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int err = errno;
    ::close(fd);
    if (data == MAP_FAILED) {
        return std::unexpected(os_error(err));
    }

    return ShmMapping(data, size, true, std::move(path));
}

std::expected<ShmMapping, std::error_code> ShmMapping::open_read_only(std::string_view name,
                                                                      std::size_t size) noexcept {
    if (!is_valid_name(name) || size == 0) {
        return std::unexpected(invalid_argument());
    }
    const std::string path = posix_name(name);

    const int fd = ::shm_open(path.c_str(), O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return std::unexpected(os_error(errno));
    }

    const auto object_size = check_owner(fd);
    if (!object_size) {
        ::close(fd);
        return std::unexpected(object_size.error());
    }
    // Mapping past the end of the object would SIGBUS.
    if (*object_size < size) {
        ::close(fd);
        return std::unexpected(std::make_error_code(std::errc::result_out_of_range));
    }

    void* data = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    const int err = errno;
    ::close(fd);
    if (data == MAP_FAILED) {
        return std::unexpected(os_error(err));
    }

    return ShmMapping(data, size, false, std::string{});
}

void ShmMapping::reset() noexcept {
    if (data_ != nullptr) {
        ::munmap(data_, size_);
    }
    if (!owned_name_.empty()) {
        ::shm_unlink(owned_name_.c_str());
    }
    data_ = nullptr;
    size_ = 0;
    writable_ = false;
    owned_name_.clear();
}

} // namespace am::pal
