// platform/subprocess.cpp — cancellable subprocess execution (task 3.5).
//
// Replaces the original _popen/popen wrapper with CreateProcess (Windows) /
// fork+exec (POSIX) so the caller can kill the child process mid-flight via
// a cancel flag. This is needed so folder switches and program shutdown
// don't block waiting for a slow `git status` to finish.
#include "platform/subprocess.h"

#include <string>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace diffcue::platform::subprocess {

namespace {

#if defined(_WIN32)

// Quote one argument for the Windows CRT argv parser. Backslashes need
// doubling only before a literal quote or the closing quote.
std::string quote_arg(const std::string& arg) {
    std::string out = "\"";
    size_t slashes = 0;
    for (char c : arg) {
        if (c == '\\') { ++slashes; continue; }
        out.append(c == '"' ? 2 * slashes + 1 : slashes, '\\');
        out += c;
        slashes = 0;
    }
    out.append(2 * slashes, '\\');
    out += '"';
    return out;
}

std::optional<std::string> run_capture_impl(const std::string& cmd,
                                            const std::vector<std::string>& args,
                                            const std::atomic<bool>* cancel,
                                            bool merge_stderr) {
    std::string full = quote_arg(cmd);
    for (const auto& arg : args) full += ' ' + quote_arg(arg);
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, full.data(),
                                     static_cast<int>(full.size()), nullptr, 0);
    if (!length) return {};
    std::wstring cmdline(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, full.data(),
                        static_cast<int>(full.size()), cmdline.data(), length);

    HANDLE child_out_read = nullptr, child_out_write = nullptr;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;
    if (!CreatePipe(&child_out_read, &child_out_write, &sa, 0)) return {};
    SetHandleInformation(child_out_read, HANDLE_FLAG_INHERIT, 0);

    HANDLE null_err = merge_stderr ? INVALID_HANDLE_VALUE :
        CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!merge_stderr && null_err == INVALID_HANDLE_VALUE) {
        CloseHandle(child_out_read);
        CloseHandle(child_out_write);
        return {};
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = child_out_write;
    si.hStdError = merge_stderr ? child_out_write : null_err;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (null_err != INVALID_HANDLE_VALUE) CloseHandle(null_err);
    CloseHandle(child_out_write);
    if (!ok) { CloseHandle(child_out_read); return {}; }

    std::string output;
    char buffer[4096];
    DWORD n_read = 0;

    while (true) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
        DWORD available = 0;
        if (!PeekNamedPipe(child_out_read, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available == 0) {
            DWORD exit_code = 0;
            if (GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code != STILL_ACTIVE) break;
            Sleep(10);
            continue;
        }
        DWORD to_read = (available < sizeof(buffer)) ? available : (DWORD)sizeof(buffer);
        if (!ReadFile(child_out_read, buffer, to_read, &n_read, nullptr) || n_read == 0) break;
        output.append(buffer, n_read);
    }

    WaitForSingleObject(pi.hProcess, cancel ? 2000 : INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(child_out_read);
    if (exit_code != 0 || (cancel && cancel->load(std::memory_order_relaxed))) return {};
    return output;
}

#else

std::optional<std::string> run_capture_impl(const std::string& cmd,
                                            const std::vector<std::string>& args,
                                            const std::atomic<bool>* cancel,
                                            bool merge_stderr) {
    // Build argv before fork: allocating in the child of a multithreaded
    // process can deadlock on a lock held by another thread at fork time.
    std::vector<const char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(cmd.c_str());
    for (const auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);

    int pipefd[2];
    if (pipe(pipefd) != 0) return {};

    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return {}; }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        if (merge_stderr) {
            dup2(pipefd[1], STDERR_FILENO);
        } else {
            int null_err = open("/dev/null", O_WRONLY);
            if (null_err < 0) _exit(127);
            if (null_err != STDERR_FILENO) {
                dup2(null_err, STDERR_FILENO);
                close(null_err);
            }
        }
        close(pipefd[1]);
        execvp(cmd.c_str(), const_cast<char* const*>(argv.data()));
        _exit(127);
    }

    close(pipefd[1]);
    std::string output;
    char buffer[4096];

    while (true) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            kill(pid, SIGTERM);
            break;
        }
        struct pollfd pfd;
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 100);
        if (rc < 0) { if (errno == EINTR) continue; break; }
        if (rc == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            ssize_t n;
            while ((n = read(pipefd[0], buffer, sizeof(buffer))) > 0) output.append(buffer, n);
            break;
        }
        if (pfd.revents & POLLIN) {
            ssize_t n = read(pipefd[0], buffer, sizeof(buffer));
            if (n <= 0) break;
            output.append(buffer, n);
        }
    }

    close(pipefd[0]);
    int status = 0;
    if (cancel) {
        for (int i = 0; i < 50; ++i) {
            if (waitpid(pid, &status, WNOHANG) == pid) goto done;
            usleep(10000);
        }
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    } else {
        waitpid(pid, &status, 0);
    }
done:
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        (cancel && cancel->load(std::memory_order_relaxed))) return {};
    return output;
}

#endif

}  // namespace

std::string run_capture(const std::string& cmd, const std::vector<std::string>& args,
                        const std::atomic<bool>* cancel) {
    return run_capture_impl(cmd, args, cancel, true).value_or(std::string{});
}

std::optional<std::string> capture_stdout(const std::string& cmd,
                                          const std::vector<std::string>& args,
                                          const std::atomic<bool>* cancel) {
    return run_capture_impl(cmd, args, cancel, false);
}

bool run_succeeds(const std::string& cmd, const std::vector<std::string>& args) {
    return capture_stdout(cmd, args).has_value();
}

}  // namespace diffcue::platform::subprocess
