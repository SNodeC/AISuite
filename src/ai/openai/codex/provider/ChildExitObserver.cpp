/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/provider/ChildExitObserver.h"

#include "core/eventreceiver/ReadEventReceiver.h"
#include "core/system/unistd.h"

#include <Log.h>
#include <cerrno>
#include <csignal>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <utility>
#include <utils/Timeval.h>

namespace ai::openai::codex::provider {

    namespace {

        int openPidFd(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
            return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#else
            static_cast<void>(pid);
            errno = ENOSYS;
            return -1;
#endif
        }

        int relocateAboveStandardDescriptors(int descriptor) {
            int relocated = descriptor;
            if (descriptor >= 0 && descriptor <= STDERR_FILENO) {
                relocated = ::fcntl(descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
                const int savedErrno = errno;
                core::system::close(descriptor);
                errno = savedErrno;
            }
            return relocated;
        }

    } // namespace

    ChildExitObserver* ChildExitObserver::observe(pid_t pid, Callback onExit, Callback onClosed) {
        const int pidfd = relocateAboveStandardDescriptors(openPidFd(pid));
        if (pidfd < 0) {
            return nullptr;
        }
        try {
            return new ChildExitObserver(pidfd, std::move(onExit), std::move(onClosed));
        } catch (...) {
            core::system::close(pidfd);
            return nullptr;
        }
    }

    void ChildExitObserver::terminateAndReap(pid_t pid) noexcept {
        if (pid > 0) {
            static_cast<void>(::kill(-pid, SIGTERM));
            const int pidfd = relocateAboveStandardDescriptors(openPidFd(pid));
            if (pidfd >= 0) {
                pollfd descriptor{.fd = pidfd, .events = POLLIN, .revents = 0};
                static_cast<void>(::poll(&descriptor, 1, 1000));
                core::system::close(pidfd);
            }
            // The group can outlive its leader. Retire it while the pid is still reserved.
            static_cast<void>(::kill(-pid, SIGKILL));

            int status = 0;
            pid_t waited = -1;
            do {
                waited = ::waitpid(pid, &status, 0);
            } while (waited < 0 && errno == EINTR);
        }
    }

    ChildExitObserver::ChildExitObserver(int pidfd, Callback onExit, Callback onClosed)
        : core::eventreceiver::ReadEventReceiver(
              "codex app-server pidfd",
              snode::log::Scope{.origin = snode::log::Origin::Application,
                                .boundary = snode::log::Boundary::Application,
                                .component = "codex.provider",
                                .identity = {.instance = "app-server"}},
              TIMEOUT::DISABLE)
        , onExit_(std::move(onExit))
        , onClosed_(std::move(onClosed)) {
        if (!ReadEventReceiver::enable(pidfd)) {
            throw std::runtime_error("unable to register app-server pidfd");
        }
    }

    ChildExitObserver::~ChildExitObserver() {
        core::system::close(getRegisteredFd());
    }

    void ChildExitObserver::detach() noexcept {
        onExit_ = {};
        onClosed_ = {};
        if (ReadEventReceiver::isEnabled()) {
            ReadEventReceiver::disable();
        }
    }

    void ChildExitObserver::drain() {
        setTimeout(utils::Timeval({1, 0}));
    }

    void ChildExitObserver::readEvent() {
        // Keep the pid reserved while the independent stdout sink drains.
        suspend();
        drain();
        if (const auto callback = onExit_) {
            callback(this);
        }
    }

    void ChildExitObserver::readTimeout() {
        setTimeout(TIMEOUT::DISABLE);
        if (isSuspended()) {
            disable();
        }
        if (const auto callback = onExit_) {
            callback(this);
        }
    }

    void ChildExitObserver::unobservedEvent() {
        Callback callback = std::move(onClosed_);
        if (callback) {
            callback(this);
        }
        delete this;
    }

    void ChildExitObserver::shutdownEvent(const core::ShutdownContext&) {
        const auto callback = std::move(onClosed_);
        detach();
        if (callback) {
            callback(this);
        }
    }

} // namespace ai::openai::codex::provider
