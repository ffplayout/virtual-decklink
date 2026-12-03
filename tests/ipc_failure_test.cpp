#include <cerrno>
#include <unistd.h>

// Exercise cleanup after shared-memory creation succeeds but sizing fails.
static int fail_truncate(int, off_t)
{
    errno = ENOSPC;
    return -1;
}

#define ftruncate fail_truncate
#include "../ipc/ipc.hpp"
#undef ftruncate

#include <cstdio>

int main()
{
    const auto name = std::string("/vdl-failure-") + std::to_string(getpid());
    if (vdl::ipc::Writer::create(name)) return 1;
    const auto fd = shm_open(name.c_str(), O_RDONLY, 0);
    if (fd >= 0) {
        close(fd);
        shm_unlink(name.c_str());
        return 1;
    }
    if (errno != ENOENT) return 1;
    std::puts("IPC allocation failure cleanup passed");
}
