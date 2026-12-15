/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/provider/StdioAppServer.h"

#include "ai/openai/codex/bridge/CodexBridge.h"
#include "ai/openai/codex/provider/ChildExitObserver.h"
#include "core/pipe/Pipe.h"
#include "core/pipe/PipeSink.h"
#include "core/pipe/PipeSource.h"
#include "utils/Timeval.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <initializer_list>
#include <iostream>
#include <nlohmann/json.hpp>
#include <spawn.h>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace ai::openai::codex::provider {

    namespace {
        std::vector<char*> pointers(std::vector<std::string>& values) {
            std::vector<char*> result;
            result.reserve(values.size() + 1);
            for (std::string& value : values) {
                result.push_back(value.data());
            }
            result.push_back(nullptr);
            return result;
        }

        std::vector<std::string> childEnvironment(const std::vector<std::pair<std::string, std::string>>& overrides) {
            std::vector<std::string> result;
            for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
                result.emplace_back(*entry);
            }
            for (const auto& [name, value] : overrides) {
                const std::string prefix = name + '=';
                std::erase_if(result, [&prefix](const std::string& entry) {
                    return entry.starts_with(prefix);
                });
                result.push_back(prefix + value);
            }
            return result;
        }

    } // namespace

    StdioAppServer::StdioAppServer(bridge::CodexBridge& bridge, StdioAppServerOptions options)
        : bridge_(bridge)
        , options_(std::move(options))
        , stdoutFramer_(options_.maximumFrameBytes) {
        bridge_.setAppServer(this);
    }

    StdioAppServer::~StdioAppServer() {
        stop();
        bridge_.setAppServer(nullptr);
    }

    bool StdioAppServer::start() {
        if (connected_ || childPid_ > 0) {
            return false;
        }
        stopping_ = false;
        stdoutFramer_.reset();

        core::pipe::Pipe stdinPipe(O_CLOEXEC, "codex-appserver-stdin");
        core::pipe::Pipe stdoutPipe(O_CLOEXEC, "codex-appserver-stdout");
        core::pipe::Pipe stderrPipe(O_CLOEXEC, "codex-appserver-stderr");
        if (!stdinPipe.hasReadFd() || !stdinPipe.hasWriteFd() || !stdoutPipe.hasReadFd() || !stdoutPipe.hasWriteFd() ||
            !stderrPipe.hasReadFd() || !stderrPipe.hasWriteFd()) {
            std::cerr << "codex-bridge: unable to create app-server pipes\n";
            return false;
        }

        posix_spawn_file_actions_t actions{};
        if (posix_spawn_file_actions_init(&actions) != 0) {
            return false;
        }
        int setupError = 0;
        const auto addAction = [&setupError](int result) {
            if (setupError == 0 && result != 0) {
                setupError = result;
            }
        };
        addAction(posix_spawn_file_actions_adddup2(&actions, stdinPipe.getReadFd(), STDIN_FILENO));
        addAction(posix_spawn_file_actions_adddup2(&actions, stdoutPipe.getWriteFd(), STDOUT_FILENO));
        addAction(posix_spawn_file_actions_adddup2(&actions, stderrPipe.getWriteFd(), STDERR_FILENO));
        for (const int descriptor : {stdinPipe.getReadFd(),
                                     stdinPipe.getWriteFd(),
                                     stdoutPipe.getReadFd(),
                                     stdoutPipe.getWriteFd(),
                                     stderrPipe.getReadFd(),
                                     stderrPipe.getWriteFd()}) {
            if (descriptor > STDERR_FILENO) {
                addAction(posix_spawn_file_actions_addclose(&actions, descriptor));
            }
        }

        posix_spawnattr_t attributes{};
        const int attributeResult = posix_spawnattr_init(&attributes);
        if (setupError == 0 && attributeResult != 0) {
            setupError = attributeResult;
        }
        if (attributeResult == 0) {
            addAction(posix_spawnattr_setpgroup(&attributes, 0));
            addAction(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP));
        }

        std::vector<std::string> arguments;
        arguments.reserve(options_.arguments.size() + 1);
        arguments.push_back(options_.executable);
        arguments.insert(arguments.end(), options_.arguments.begin(), options_.arguments.end());
        std::vector<char*> argumentPointers = pointers(arguments);
        std::vector<std::string> environment = childEnvironment(options_.environment);
        std::vector<char*> environmentPointers = pointers(environment);

        pid_t spawnedPid = -1;
        if (setupError == 0) {
            setupError = posix_spawnp(&spawnedPid,
                                      options_.executable.c_str(),
                                      &actions,
                                      attributeResult == 0 ? &attributes : nullptr,
                                      argumentPointers.data(),
                                      environmentPointers.data());
        }
        if (attributeResult == 0) {
            static_cast<void>(posix_spawnattr_destroy(&attributes));
        }
        static_cast<void>(posix_spawn_file_actions_destroy(&actions));
        if (setupError != 0) {
            std::cerr << "codex-bridge: unable to spawn app-server: " << std::strerror(setupError) << '\n';
            return false;
        }

        childPid_ = spawnedPid;
        stdinPipe.closeRead();
        stdoutPipe.closeWrite();
        stderrPipe.closeWrite();

        stdinWriter_ = stdinPipe.releaseWriteAsSource(options_.maximumQueuedInputBytes, utils::Timeval({0, 0}));
        stdoutReader_ = stdoutPipe.releaseReadAsSink(core::pipe::PipeSink::DEFAULT_MAX_BYTES_PER_EVENT, utils::Timeval({0, 0}));
        stderrReader_ = stderrPipe.releaseReadAsSink(core::pipe::PipeSink::DEFAULT_MAX_BYTES_PER_EVENT, utils::Timeval({0, 0}));
        if (stdinWriter_ == nullptr || stdoutReader_ == nullptr || stderrReader_ == nullptr) {
            std::cerr << "codex-bridge: unable to attach app-server pipe receivers\n";
            transitionToStopped("unable to attach app-server pipe receivers");
            return false;
        }

        stdinWriter_->setOnClosed([this] {
            stdinWriter_ = nullptr;
            if (childObserver_ && !childObserver_->isSuspended()) {
                childObserver_->drain();
            }
        });
        stdoutReader_->setOnData([this](const char* data, std::size_t length) {
            receiveStdout(data, length);
            if (childObserver_ && childObserver_->isSuspended()) {
                childObserver_->drain();
            }
        });
        stdoutReader_->setOnError([](int error) {
            std::clog << "codex-bridge: stdout error: " << std::strerror(error) << '\n';
        });
        stdoutReader_->setOnClosed([this] {
            stdoutReader_ = nullptr;
            if (childObserver_ && childObserver_->isSuspended()) {
                childExitReady(childObserver_);
            } else if (childObserver_) {
                childObserver_->drain();
                if (stdinWriter_) {
                    stdinWriter_->close();
                }
            }
        });
        stderrReader_->setOnData([this](const char* data, std::size_t length) {
            receiveStderr(data, length);
        });
        stderrReader_->setOnClosed([this]() {
            stderrReader_ = nullptr;
        });

        if (!observeChild()) {
            std::cerr << "codex-bridge: unable to observe app-server process with pidfd\n";
            transitionToStopped("unable to observe app-server process");
            return false;
        }
        connected_ = true;
        std::clog << "codex-bridge: app-server spawned pid=" << childPid_ << '\n';
        bridge_.appServerConnected();
        return true;
    }

    void StdioAppServer::stop() {
        if (!stopping_) {
            stopping_ = true;
            transitionToStopped("app-server stopped");
        }
    }

    bool StdioAppServer::send(const nlohmann::json& message) {
        bool admitted = false;
        if (isConnected()) {
            try {
                const auto frame = protocol::JsonLineFramer::encode(message, options_.maximumFrameBytes);
                admitted = stdinWriter_->send(frame);
                if (!admitted) {
                    std::clog << "codex-bridge: app-server stdin rejected frame bytes=" << frame.size()
                              << " queued=" << stdinWriter_->getQueuedBytes() << '\n';
                }
            } catch (const std::exception& exception) {
                std::clog << "codex-bridge: app-server frame rejected reason=" << exception.what() << '\n';
            }
        }
        return admitted;
    }

    bool StdioAppServer::isConnected() const noexcept {
        return connected_ && stdinWriter_ && stdoutReader_ && childObserver_ && !childObserver_->isSuspended();
    }

    pid_t StdioAppServer::pid() const noexcept {
        return childPid_;
    }

    void StdioAppServer::receiveStdout(const char* data, std::size_t length) {
        bool accepted = false;
        try {
            accepted = stdoutFramer_.consume(
                std::string_view(data, length),
                [this](nlohmann::json message) {
                    bridge_.receiveFromAppServer(message);
                },
                [](std::string error) {
                    std::clog << "codex-bridge: invalid app-server frame reason=" << error << '\n';
                });
        } catch (const std::exception& exception) {
            std::clog << "codex-bridge: app-server message dispatch failed reason=" << exception.what() << '\n';
            transportClosed("app-server message dispatch failed");
            return;
        } catch (...) {
            transportClosed("app-server message dispatch failed");
            return;
        }
        if (!accepted) {
            transportClosed("invalid or oversized app-server JSONL frame");
        }
    }

    void StdioAppServer::receiveStderr(const char* data, std::size_t length) {
        stderrBuffer_.append(data, length);
        while (true) {
            const std::size_t newline = stderrBuffer_.find('\n');
            if (newline == std::string::npos) {
                if (stderrBuffer_.size() > 64 * 1024) {
                    stderrBuffer_.erase(0, stderrBuffer_.size() - 64 * 1024);
                }
                return;
            }
            std::clog << "codex-app-server: " << stderrBuffer_.substr(0, newline) << '\n';
            stderrBuffer_.erase(0, newline + 1);
        }
    }

    void StdioAppServer::transportClosed(std::string reason) {
        std::clog << "codex-bridge: app-server transport closed reason=" << reason << '\n';
        if (stdoutReader_) {
            stdoutReader_->close();
        }
    }

    void StdioAppServer::transitionToStopped(std::string reason) {
        if (auto* observer = std::exchange(childObserver_, nullptr)) {
            observer->detach();
        }
        detachCallbacks();
        if (childPid_ > 0) {
            if (!connected_) {
                static_cast<void>(::kill(-childPid_, SIGKILL));
            }
            ChildExitObserver::terminateAndReap(std::exchange(childPid_, -1));
        }
        if (std::exchange(connected_, false)) {
            bridge_.appServerDisconnected(reason);
        }
    }

    bool StdioAppServer::observeChild() {
        childObserver_ = ChildExitObserver::observe(
            childPid_,
            [this](ChildExitObserver* observer) {
                // Retire the group upon leader exit or expired pipe-close grace.
                // The reserved pid and stdout sink remain valid until the drain completes.
                if (observer->isEnabled()) {
                    static_cast<void>(::kill(-childPid_, SIGKILL));
                }
                childExitReady(observer);
            },
            [this](ChildExitObserver*) {
                childObserver_ = nullptr;
            });
        return childObserver_ != nullptr;
    }

    void StdioAppServer::childExitReady(ChildExitObserver* observer) {
        if (observer->isSuspended() && (!stdoutReader_ || !observer->isEnabled())) {
            if (stdoutFramer_.bufferedBytes()) {
                std::clog << "codex-bridge: incomplete final app-server frame\n";
            }
            int status = 0;
            pid_t waited = -1;
            do {
                waited = ::waitpid(childPid_, &status, WNOHANG);
            } while (waited < 0 && errno == EINTR);
            const int result = waited != childPid_ ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            childPid_ = -1;
            std::clog << "codex-bridge: app-server process exited status=" << result << '\n';
            transitionToStopped(stdoutReader_ ? "app-server stdout drain timed out; delivery unknown" : "app-server process exited");
            if (!stopping_ && options_.onExit) {
                try {
                    options_.onExit(result);
                } catch (...) {
                    std::clog << "codex-bridge: app-server exit callback failed\n";
                }
            }
        }
    }

    void StdioAppServer::detachCallbacks() {
        if (stdinWriter_ != nullptr) {
            stdinWriter_->setOnClosed({});
            stdinWriter_->close();
            stdinWriter_ = nullptr;
        }
        for (auto** reader : {&stdoutReader_, &stderrReader_}) {
            if (auto* sink = std::exchange(*reader, nullptr)) {
                sink->setOnData({});
                sink->setOnError({});
                sink->setOnClosed({});
                sink->close();
            }
        }
    }

} // namespace ai::openai::codex::provider
