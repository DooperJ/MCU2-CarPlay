#include "common/exec.h"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace carplay {

std::string run_output(const std::string& command, size_t max) {
    std::string out;
    FILE* p = ::popen(command.c_str(), "re");
    if (!p) return out;
    char buf[1024];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) {
        if (out.size() < max) out.append(buf, std::min(n, max - out.size()));
    }
    ::pclose(p);
    return out;
}

bool run_detached(const std::vector<std::string>& args, const std::string& log) {
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const long most = std::min(::sysconf(_SC_OPEN_MAX), 65536L);
    const pid_t child = ::fork();
    if (child < 0) return false;
    if (child == 0) { // other threads are gone: only plain system calls from here on
        ::setsid();
        const pid_t again = ::fork(); // nobody has to wait for that one
        if (again != 0) ::_exit(again < 0 ? 1 : 0);
        const int in = ::open("/dev/null", O_RDONLY), out = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        ::dup2(in, 0);
        ::dup2(out >= 0 ? out : in, 1);
        ::dup2(out >= 0 ? out : in, 2);
        for (int fd = 3; fd < most; ++fd) ::close(fd);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    return ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace carplay
