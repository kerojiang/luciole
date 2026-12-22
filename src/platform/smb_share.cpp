#include "platform/smb_share.h"

#include "fs/gio_ptr.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <gio/gio.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
  constexpr std::size_t kMaxCaptureBytes = 64 * 1024;
  constexpr int kPollIntervalMs = 50;

  std::string_view trimView(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
      text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
      text.remove_suffix(1);
    }
    return text;
  }

  std::string trimmed(std::string_view text) { return std::string(trimView(text)); }

  std::string lowercase(std::string_view text) {
    std::string value(text);
    for (auto& c : value) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return value;
  }

  std::string truncateUtf8(std::string text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) {
      return text;
    }
    std::size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    text.resize(cut);
    return text;
  }

  struct CaptureResult {
    bool started = true;
    bool timedOut = false;
    int exitCode = -1;
    std::string out;
    std::string err;
  };

  // Reads whatever is available on a non-blocking pipe, keeping at most kMaxCaptureBytes.
  void readAvailable(int fd, std::string& target) {
    std::array<char, 4096> buffer{};
    while (true) {
      const ssize_t n = ::read(fd, buffer.data(), buffer.size());
      if (n > 0) {
        if (target.size() < kMaxCaptureBytes) {
          const auto room = kMaxCaptureBytes - target.size();
          target.append(buffer.data(), std::min(static_cast<std::size_t>(n), room));
        }
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
  }

  // Runs argv[0] via execvp with stdout/stderr captured separately, killing its process group after `timeout`.
  CaptureResult runCapture(const std::vector<std::string>& args, std::chrono::milliseconds timeout) {
    CaptureResult result;
    if (args.empty()) {
      result.started = false;
      return result;
    }
    std::vector<char*> rawArgv;
    rawArgv.reserve(args.size() + 1);
    for (const auto& arg : args) {
      rawArgv.push_back(const_cast<char*>(arg.c_str()));
    }
    rawArgv.push_back(nullptr);

    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe2(outPipe, O_CLOEXEC) != 0 || ::pipe2(errPipe, O_CLOEXEC) != 0) {
      if (outPipe[0] >= 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
      }
      result.started = false;
      result.err = std::strerror(errno);
      return result;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(outPipe[0]);
      ::close(outPipe[1]);
      ::close(errPipe[0]);
      ::close(errPipe[1]);
      result.started = false;
      result.err = std::strerror(errno);
      return result;
    }
    if (pid == 0) {
      (void)::setpgid(0, 0);
      (void)::dup2(outPipe[1], STDOUT_FILENO);
      (void)::dup2(errPipe[1], STDERR_FILENO);
      ::close(outPipe[0]);
      ::close(outPipe[1]);
      ::close(errPipe[0]);
      ::close(errPipe[1]);
      ::execvp(rawArgv[0], rawArgv.data());
      ::_exit(127);
    }
    (void)::setpgid(pid, pid);
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    (void)::fcntl(outPipe[0], F_SETFL, O_NONBLOCK);
    (void)::fcntl(errPipe[0], F_SETFL, O_NONBLOCK);

    bool outOpen = true;
    bool errOpen = true;
    bool exited = false;
    bool timedOut = false;
    int status = 0;
    int exitCode = -1;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      std::array<pollfd, 2> fds{};
      nfds_t count = 0;
      if (outOpen) {
        fds[count++] = {.fd = outPipe[0], .events = POLLIN, .revents = 0};
      }
      if (errOpen) {
        fds[count++] = {.fd = errPipe[0], .events = POLLIN, .revents = 0};
      }
      if (count > 0) {
        (void)::poll(fds.data(), count, kPollIntervalMs);
        for (nfds_t index = 0; index < count; ++index) {
          if (fds[index].revents == 0) {
            continue;
          }
          if (fds[index].fd == outPipe[0]) {
            readAvailable(outPipe[0], result.out);
            if ((fds[index].revents & (POLLHUP | POLLERR)) != 0 && (fds[index].revents & POLLIN) == 0) {
              outOpen = false;
            }
          } else {
            readAvailable(errPipe[0], result.err);
            if ((fds[index].revents & (POLLHUP | POLLERR)) != 0 && (fds[index].revents & POLLIN) == 0) {
              errOpen = false;
            }
          }
        }
      } else {
        ::usleep(kPollIntervalMs * 1000);
      }
      int probe = 0;
      const pid_t waited = ::waitpid(pid, &probe, WNOHANG);
      if (waited == pid) {
        exited = true;
        status = probe;
        if (WIFEXITED(status)) {
          exitCode = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
          exitCode = 128 + WTERMSIG(status);
        }
        // The child has exited; drain what is left in the pipes and stop (descendants cannot hold this up).
        if (outOpen) {
          readAvailable(outPipe[0], result.out);
          ::close(outPipe[0]);
          outOpen = false;
        }
        if (errOpen) {
          readAvailable(errPipe[0], result.err);
          ::close(errPipe[0]);
          errOpen = false;
        }
        break;
      }
      if (!timedOut && std::chrono::steady_clock::now() >= deadline) {
        timedOut = true;
        (void)::kill(-pid, SIGKILL);
        (void)::kill(pid, SIGKILL);
      }
    }
    if (!exited) {
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        exitCode = 128 + WTERMSIG(status);
      }
    }
    if (outOpen) {
      ::close(outPipe[0]);
    }
    if (errOpen) {
      ::close(errPipe[0]);
    }
    result.timedOut = timedOut;
    result.exitCode = exitCode;
    return result;
  }
} // namespace

namespace luciole {
  bool smbShareInstalled() {
    static const bool installed = [] {
      const GString net(g_find_program_in_path("net"));
      const GString smbd(g_find_program_in_path("smbd"));
      return static_cast<bool>(net) && static_cast<bool>(smbd);
    }();
    return installed;
  }

  std::string smbShareNameProblem(std::string_view name) {
    const std::string_view trimmedName = trimView(name);
    if (trimmedName.empty()) {
      return i18n::tr("smb.share.error.empty-name");
    }
    static constexpr std::string_view kForbidden = "/\\:*?\"<>|";
    for (const char c : trimmedName) {
      if (kForbidden.find(c) != std::string_view::npos) {
        return i18n::tr("smb.share.error.invalid-character", "character", std::string(1, c));
      }
    }
    return {};
  }

  std::vector<std::string> smbUsershareArgs(const SmbShareRequest& request) {
    return {
        "net",
        "usershare",
        "add",
        request.name,
        request.folder,
        request.comment,
        request.writable ? "S-1-1-0:F" : "S-1-1-0:R",
        request.guest ? "guest_ok=y" : "guest_ok=n",
    };
  }

  bool parseSmbGuestsAllowed(std::string_view testparmOutput) {
    bool allowed = false;
    while (!testparmOutput.empty()) {
      const std::size_t newline = testparmOutput.find('\n');
      const std::string_view line =
          newline == std::string_view::npos ? testparmOutput : testparmOutput.substr(0, newline);
      testparmOutput =
          newline == std::string_view::npos ? std::string_view{} : testparmOutput.substr(newline + 1);
      const std::string_view trimmedLine = trimView(line);
      if (trimmedLine.empty() || trimmedLine.front() == '#' || trimmedLine.front() == ';') {
        continue;
      }
      const std::size_t equals = trimmedLine.find('=');
      if (equals == std::string_view::npos) {
        continue;
      }
      if (lowercase(trimView(trimmedLine.substr(0, equals))) == "usershare allow guests") {
        allowed = lowercase(trimView(trimmedLine.substr(equals + 1))) == "yes";
      }
    }
    return allowed;
  }

  bool probeSmbGuestsAllowed(std::chrono::milliseconds timeout) {
    const CaptureResult result = runCapture({"testparm", "-s"}, timeout);
    if (!result.started || result.timedOut || result.exitCode != 0) {
      return false;
    }
    return parseSmbGuestsAllowed(result.out);
  }

  SmbShareResult addSmbUsershare(const SmbShareRequest& request, std::chrono::milliseconds timeout) {
    SmbShareResult share;
    if (const auto problem = smbShareNameProblem(request.name); !problem.empty()) {
      share.error = problem;
      return share;
    }
    const CaptureResult result = runCapture(smbUsershareArgs(request), timeout);
    if (!result.started) {
      const std::string detail = result.err.empty() ? std::string("unknown error") : trimmed(result.err);
      share.error = i18n::tr("smb.share.error.spawn", "detail", detail);
      return share;
    }
    if (result.timedOut) {
      share.error = i18n::tr("smb.share.error.timeout");
      return share;
    }
    if (result.exitCode != 0) {
      std::string detail = trimmed(result.err);
      if (detail.empty()) {
        detail = trimmed(result.out);
      }
      if (detail.empty()) {
        detail = "unknown error";
      }
      detail = truncateUtf8(std::move(detail), 200);
      share.error = i18n::tr("smb.share.error.failed", "detail", detail);
      return share;
    }
    share.ok = true;
    return share;
  }

  SmbShareResult removeSmbUsershare(std::string_view name, std::chrono::milliseconds timeout) {
    SmbShareResult share;
    const std::string trimmedName = trimmed(name);
    if (trimmedName.empty()) {
      share.error = i18n::tr("smb.share.error.empty-name");
      return share;
    }
    const CaptureResult result = runCapture({"net", "usershare", "delete", trimmedName}, timeout);
    if (!result.started) {
      const std::string detail = result.err.empty() ? std::string("unknown error") : trimmed(result.err);
      share.error = i18n::tr("smb.share.error.spawn", "detail", detail);
      return share;
    }
    if (result.timedOut) {
      share.error = i18n::tr("smb.share.error.unshare-timeout");
      return share;
    }
    if (result.exitCode != 0) {
      std::string detail = trimmed(result.err);
      if (detail.empty()) {
        detail = trimmed(result.out);
      }
      if (detail.empty()) {
        detail = "unknown error";
      }
      detail = truncateUtf8(std::move(detail), 200);
      share.error = i18n::tr("smb.share.error.unshare-failed", "detail", detail);
      return share;
    }
    share.ok = true;
    return share;
  }
} // namespace luciole
