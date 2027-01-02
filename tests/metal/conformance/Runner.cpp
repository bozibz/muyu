// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Runner.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

namespace {

struct Stream {
    int descriptor;
    std::string text = {};
    bool drain() {                                         // false at its end
        char bytes[4096];
        ssize_t count = read(descriptor, bytes, sizeof bytes);
        if (count > 0) text.append(bytes, size_t(count));
        return count > 0;
    }
};

std::string lastLine(const std::string &text) {
    size_t end = text.find_last_not_of("\n ");
    if (end == std::string::npos) return "it says nothing";
    size_t start = text.find_last_of('\n', end);
    start = start == std::string::npos ? 0 : start + 1;
    return text.substr(start, end - start + 1);
}

Outcome judge(const std::string &reports, const std::string &output, int status, bool hung, int seconds) {
    std::vector<std::string> problems;
    std::string note;
    bool finished = false;
    for (size_t at = 0, end; (end = reports.find('\0', at)) != std::string::npos; at = end + 1) {
        std::string text = reports.substr(at + 1, end - at - 1);
        switch (reports[at]) {
        case Passed: finished = true; break;
        case Refused: finished = true; note = "not supported: " + text; break;
        default: problems.push_back(text);
        }
    }
    if (hung) problems.push_back("no answer within " + std::to_string(seconds) + " s");
    else if (WIFSIGNALED(status)) problems.push_back(std::string("crashed: ") + strsignal(WTERMSIG(status)) + ": " + lastLine(output));
    else if (!finished && problems.empty()) problems.push_back("ended without a result: " + lastLine(output));
    if (problems.empty()) return {true, note};
    std::string reason = problems[0];
    for (size_t i = 1; i < problems.size() && i < 4; i++) reason += "; " + problems[i];
    if (problems.size() > 4) reason += "; and " + std::to_string(problems.size() - 4) + " more";
    return {false, reason};
}

time_t uptime() {                                          // which nobody sets while a case runs
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

bool closedPipe(int (&ends)[2]) {
    if (pipe(ends)) return false;
    for (int end : ends) fcntl(end, F_SETFD, FD_CLOEXEC);
    return true;
}

}  // namespace

void report(Report kind, const char *text) {
    std::string line = std::string(1, char(kind)) + text;
    if (write(reportDescriptor, line.c_str(), line.size() + 1) < 0) perror(line.c_str());
}

int spawn(const std::vector<std::string> &arguments, const std::vector<Descriptor> &descriptors, bool ownGroup, int *process) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (Descriptor one : descriptors) posix_spawn_file_actions_adddup2(&actions, one.given, one.as);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    if (ownGroup) posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    std::vector<char *> list;
    for (const std::string &argument : arguments) list.push_back(const_cast<char *>(argument.c_str()));
    list.push_back(nullptr);
    int error = posix_spawn(process, list[0], &actions, &attributes, list.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}

Outcome runApart(const std::vector<std::string> &arguments, int seconds) {
    int reports[2], output[2], process, status = 0;
    if (!closedPipe(reports) || !closedPipe(output)) return {false, strerror(errno)};
    int error = spawn(arguments, {{output[1], STDOUT_FILENO}, {output[1], STDERR_FILENO}, {reports[1], reportDescriptor}}, true, &process);
    close(reports[1]);
    close(output[1]);
    if (error) return {false, strerror(error)};

    Stream streams[] = {{reports[0]}, {output[0]}};
    const time_t deadline = uptime() + seconds;
    bool ended = false;
    while (!ended && uptime() < deadline) {
        pollfd waits[] = {{streams[0].descriptor, POLLIN, 0}, {streams[1].descriptor, POLLIN, 0}};
        if (poll(waits, 2, 50) > 0)
            for (int i = 0; i < 2; i++)
                if (waits[i].revents && !streams[i].drain()) streams[i].descriptor = -1;   // which poll passes over
        ended = waitpid(process, &status, WNOHANG) == process;
    }
    const bool hung = !ended;
    kill(-process, SIGKILL);                               // the case when it hangs, and the processes it leaves
    for (int i = 0; !ended && i < 50; i++) {               // one stuck in the kernel may outlast this
        usleep(100000);
        ended = waitpid(process, &status, WNOHANG) == process;
    }
    for (Stream &stream : streams) {
        if (stream.descriptor < 0) continue;
        fcntl(stream.descriptor, F_SETFL, O_NONBLOCK);
        while (stream.drain()) {}
    }
    close(reports[0]);
    close(output[0]);
    return judge(streams[0].text, streams[1].text, status, hung, seconds);
}
