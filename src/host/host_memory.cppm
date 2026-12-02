module;

#include <dynamips/macros.h>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <memory>
#include <system_error>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

export module host_memory;

export namespace dynamips::host {
struct free_bytes {
  fn operator()(unsigned char *ptr) const noexcept -> void { std::free(ptr); }
};

using owned_bytes = std::unique_ptr<unsigned char, free_bytes>;

struct unmap_bytes {
  std::size_t size = 0;
  fn operator()(unsigned char *ptr) const noexcept -> void {
    static_cast<void>(munmap(ptr, size));
  }
};

using mapped_bytes = std::unique_ptr<unsigned char, unmap_bytes>;

// Anonymous pages begin zeroed and are committed by the host on demand.
fn map_zeroed(std::size_t size) noexcept
    -> std::expected<mapped_bytes, std::error_code>;

// Shared mapping of a state file, created with `fill` bytes when absent or
// shorter than size. Writes reach the file; flush() makes them durable.
struct mapped_file {
  mapped_bytes bytes;
  std::size_t size = 0;
  fn data() const noexcept -> unsigned char * { return bytes.get(); }
  fn flush() const noexcept -> std::error_code {
    if (bytes && msync(bytes.get(), size, MS_SYNC) != 0)
      return {errno, std::generic_category()};
    return {};
  }
};

fn map_file(const char *filename, std::size_t size,
              unsigned char fill) noexcept
    -> std::expected<mapped_file, std::error_code>;

struct file_buffer {
  owned_bytes bytes;
  std::size_t size;
};

fn read_file(const char *filename, bool read_contents = true) noexcept
    -> std::expected<file_buffer, std::error_code>;
fn read_file_bounded(const char *filename, std::size_t limit,
                       bool read_contents = true) noexcept
    -> std::expected<file_buffer, std::error_code>;
fn allocate_aligned(std::size_t alignment, std::size_t size) noexcept
    -> std::expected<owned_bytes, std::error_code>;
} // namespace dynamips::host

namespace dynamips::host {
namespace {
fn failure(int value) -> std::unexpected<std::error_code> {
  return std::unexpected(std::error_code{value, std::generic_category()});
}

using file = std::unique_ptr<FILE, decltype(&std::fclose)>;
} // namespace

fn read_file(const char *filename, bool read_contents) noexcept
    -> std::expected<file_buffer, std::error_code> {
  return read_file_bounded(filename, std::numeric_limits<std::size_t>::max(),
                           read_contents);
}

fn read_file_bounded(const char *filename, std::size_t limit,
                       bool read_contents) noexcept
    -> std::expected<file_buffer, std::error_code> {
  if (!filename)
    return failure(EINVAL);
  file input{std::fopen(filename, "rb"), std::fclose};
  if (!input)
    return failure(errno);
  if (fseeko(input.get(), 0, SEEK_END) != 0)
    return failure(errno);
  const let length = ftello(input.get());
  if (length < 0)
    return failure(errno);
  if (static_cast<unsigned long long>(length) >
      std::numeric_limits<std::size_t>::max())
    return failure(EOVERFLOW);
  if (fseeko(input.get(), 0, SEEK_SET) != 0)
    return failure(errno);
  const let size = static_cast<std::size_t>(length);
  if (size > limit)
    return failure(EFBIG);
  owned_bytes bytes;
  if (read_contents) {
    // Empty configuration is distinct from an absent configuration.
    bytes.reset(static_cast<unsigned char *>(std::malloc(size ? size : 1)));
    if (!bytes)
      return failure(ENOMEM);
    if (std::fread(bytes.get(), 1, size, input.get()) != size)
      return failure(std::ferror(input.get()) && errno ? errno : EIO);
  }
  if (std::fclose(input.release()) != 0)
    return failure(errno);
  return file_buffer{std::move(bytes), size};
}

fn map_zeroed(std::size_t size) noexcept
    -> std::expected<mapped_bytes, std::error_code> {
  if (!size)
    return failure(EINVAL);
  void *ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (ptr == MAP_FAILED)
    return failure(errno);
  return mapped_bytes{static_cast<unsigned char *>(ptr), unmap_bytes{size}};
}

fn map_file(const char *filename, std::size_t size,
              unsigned char fill) noexcept
    -> std::expected<mapped_file, std::error_code> {
  if (!filename || !size ||
      size > static_cast<std::size_t>(std::numeric_limits<off_t>::max()))
    return failure(EINVAL);
  const int descriptor = open(filename, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (descriptor < 0)
    return failure(errno);

  struct closer {
    int value;

    ~closer() { static_cast<void>(close(value)); }
  } const guard{descriptor};
  struct stat status{};
  if (fstat(descriptor, &status) != 0)
    return failure(errno);
  const let existing = static_cast<std::size_t>(status.st_size);
  if (existing < size && ftruncate(descriptor, static_cast<off_t>(size)) != 0)
    return failure(errno);
  void *ptr =
      mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
  if (ptr == MAP_FAILED)
    return failure(errno);
  mapped_file result{
      mapped_bytes{static_cast<unsigned char *>(ptr), unmap_bytes{size}}, size};
  if (existing < size)
    std::memset(result.data() + existing, fill, size - existing);
  return result;
}

fn allocate_aligned(std::size_t alignment, std::size_t size) noexcept
    -> std::expected<owned_bytes, std::error_code> {
  if (alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0)
    return failure(EINVAL);
  void *ptr = nullptr;
  const let status = posix_memalign(&ptr, alignment, size);
  if (status != 0)
    return failure(status);
  return owned_bytes{static_cast<unsigned char *>(ptr)};
}
} // namespace dynamips::host
