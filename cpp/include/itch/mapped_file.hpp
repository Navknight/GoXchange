#pragma once

// Read-only mmap of a whole file (Linux/POSIX), shared by the ITCH tools.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace itch {

struct Mapped {
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
  ~Mapped() {
    if (data && size)
      munmap(const_cast<std::uint8_t *>(data), size);
  }
};

inline bool mapFile(const char *path, Mapped &m) {
  const int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "cannot open %s: %s\n", path, std::strerror(errno));
    return false;
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || st.st_size == 0) {
    std::fprintf(stderr, "%s: empty or unreadable\n", path);
    close(fd);
    return false;
  }
  void *p = mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ,
                 MAP_PRIVATE, fd, 0);
  close(fd);
  if (p == MAP_FAILED) {
    std::fprintf(stderr, "mmap %s: %s\n", path, std::strerror(errno));
    return false;
  }
  madvise(p, static_cast<std::size_t>(st.st_size), MADV_SEQUENTIAL);
  m.data = static_cast<const std::uint8_t *>(p);
  m.size = static_cast<std::size_t>(st.st_size);
  return true;
}

// NASDAQ ships its sample files gzip-compressed; the tools read them raw.
inline bool isGzip(const Mapped &m) {
  return m.size >= 2 && m.data[0] == 0x1f && m.data[1] == 0x8b;
}

} // namespace itch
