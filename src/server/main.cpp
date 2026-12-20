#include "memkv/build/build_info.hpp"
#include "memkv/common/result.hpp"
#include "memkv/config/config.hpp"
#include "memkv/logging/logger.hpp"
#include "memkv/network/tcp_server.hpp"
#include "memkv/persistence/persistent_store.hpp"
#include "memkv/protocol/dispatcher.hpp"
#include "memkv/server/protocol_connection_handler.hpp"

#include <pthread.h>
#include <signal.h>

#include <cerrno>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace {

enum class Action { run, help, version };

struct CliOptions final {
    Action action{Action::run};
    std::optional<std::filesystem::path> config_path;
    std::filesystem::path data_directory{"."};
    bool data_directory_explicit{false};
};

[[nodiscard]] memkv::Result<CliOptions> parse_arguments(const int argc, char* argv[]) {
    CliOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if (argument == "--help") {
            if (options.action != Action::run || options.config_path ||
                options.data_directory_explicit) {
                return memkv::Result<CliOptions>::failure(
                    memkv::ErrorCode::invalid_argument,
                    "--help cannot be combined with other options");
            }
            options.action = Action::help;
        } else if (argument == "--version") {
            if (options.action != Action::run || options.config_path ||
                options.data_directory_explicit) {
                return memkv::Result<CliOptions>::failure(
                    memkv::ErrorCode::invalid_argument,
                    "--version cannot be combined with other options");
            }
            options.action = Action::version;
        } else if (argument == "--config") {
            if (options.action != Action::run || options.config_path || index + 1 >= argc) {
                return memkv::Result<CliOptions>::failure(
                    memkv::ErrorCode::invalid_argument,
                    "--config requires exactly one path and may appear once");
            }
            options.config_path = std::filesystem::path{argv[++index]};
        } else if (argument == "--data-dir") {
            if (options.action != Action::run || options.data_directory_explicit ||
                index + 1 >= argc || std::string_view{argv[index + 1]}.empty()) {
                return memkv::Result<CliOptions>::failure(
                    memkv::ErrorCode::invalid_argument,
                    "--data-dir requires exactly one non-empty path and may appear once");
            }
            options.data_directory = std::filesystem::path{argv[++index]};
            options.data_directory_explicit = true;
        } else {
            return memkv::Result<CliOptions>::failure(
                memkv::ErrorCode::invalid_argument,
                "unknown command-line option '" + std::string{argument} + "'");
        }
    }
    return memkv::Result<CliOptions>::success(std::move(options));
}

void print_help() {
    std::cout << "Usage: memkv_server [--config PATH] [--data-dir PATH] "
                 "[--help] [--version]\n";
}

void print_version() {
    std::cout << "MemKV " << memkv::BuildInfo::version() << '\n'
              << "git_commit=" << memkv::BuildInfo::git_commit() << '\n'
              << "compiler=" << memkv::BuildInfo::compiler() << '\n'
              << "build_type=" << memkv::BuildInfo::build_type() << '\n';
}

[[nodiscard]] sigset_t shutdown_signals() {
    sigset_t signals{};
    static_cast<void>(::sigemptyset(&signals));
    static_cast<void>(::sigaddset(&signals, SIGINT));
    static_cast<void>(::sigaddset(&signals, SIGTERM));
    return signals;
}

}  // namespace

int main(const int argc, char* argv[]) {
    memkv::Logger bootstrap_logger{std::cerr};
    try {
        auto parsed_arguments = parse_arguments(argc, argv);
        if (!parsed_arguments.has_value()) {
            bootstrap_logger.error(
                "server", parsed_arguments.error().message(),
                {{"error_code", memkv::to_string(*parsed_arguments.error().error_code())}});
            return 2;
        }

        CliOptions options = std::move(parsed_arguments).value();
        if (options.action == Action::help) {
            print_help();
            return 0;
        }
        if (options.action == Action::version) {
            print_version();
            return 0;
        }

        memkv::Config config = memkv::Config::defaults();
        if (options.config_path) {
            auto loaded = memkv::Config::load(*options.config_path);
            if (!loaded.has_value()) {
                bootstrap_logger.error(
                    "server", loaded.error().message(),
                    {{"error_code", memkv::to_string(*loaded.error().error_code())}});
                return 2;
            }
            config = std::move(loaded).value();
        }

        memkv::Logger logger{std::cerr, config.log_level()};
        memkv::persistence::PersistentStoreOptions persistent_options;
        persistent_options.storage.memory = config.memory_options();
        persistent_options.wal.directory = options.data_directory / "wal";
        persistent_options.snapshot.enabled = config.snapshot_enabled();
        persistent_options.snapshot.file_path = config.snapshot_file_path().is_absolute()
                                                     ? config.snapshot_file_path()
                                                     : options.data_directory /
                                                           config.snapshot_file_path();
        persistent_options.snapshot.temporary_path =
            config.snapshot_temporary_path().is_absolute()
                ? config.snapshot_temporary_path()
                : options.data_directory / config.snapshot_temporary_path();
        persistent_options.snapshot.automatic_interval = config.snapshot_interval();
        persistent_options.snapshot.snapshot_on_shutdown = config.snapshot_on_shutdown();
        persistent_options.snapshot.maximum_snapshot_bytes =
            config.maximum_snapshot_bytes();
        persistent_options.snapshot.maximum_key_bytes =
            config.maximum_snapshot_key_bytes();
        persistent_options.snapshot.maximum_value_bytes =
            config.maximum_snapshot_value_bytes();
        persistent_options.snapshot.validation_mode =
            config.snapshot_validation_mode() == "checksum"
                ? memkv::persistence::SnapshotValidationMode::checksum
                : memkv::persistence::SnapshotValidationMode::strict;
        persistent_options.snapshot.retained_snapshot_count =
            config.retained_snapshot_count();
        auto opened = memkv::persistence::PersistentStore::open(
            std::move(persistent_options));
        if (!opened.has_value()) {
            logger.error("server", opened.error().message(),
                         {{"error_code", memkv::to_string(
                                             *opened.error().error_code())}});
            return 1;
        }
        auto persistent_store = std::move(opened).value();
        memkv::protocol::StorageCommandDispatcher dispatcher{
            persistent_store->storage()};
        memkv::server::ProtocolConnectionHandler handler{dispatcher};
        memkv::network::TcpServer server{
            memkv::network::TcpServerOptions{
                .port = config.listen_port(),
                .maximum_connections = config.max_connections(),
            },
            handler};

        const memkv::Status started = server.start();
        if (!started.ok()) {
            logger.error("server", started.message(),
                         {{"error_code", memkv::to_string(*started.error_code())}});
            return 1;
        }

        const sigset_t signals = shutdown_signals();
        sigset_t previous_mask{};
        if (::pthread_sigmask(SIG_BLOCK, &signals, &previous_mask) != 0) {
            logger.error("server", "failed to block shutdown signals");
            return 1;
        }

        std::jthread signal_waiter{[&server, signals](const std::stop_token stop_token) {
            const timespec timeout{.tv_sec = 0, .tv_nsec = 100'000'000};
            while (!stop_token.stop_requested()) {
                const int received = ::sigtimedwait(&signals, nullptr, &timeout);
                if (received == SIGINT || received == SIGTERM) {
                    server.stop();
                    return;
                }
                if (received < 0 && errno != EAGAIN && errno != EINTR) {
                    server.stop();
                    return;
                }
            }
        }};

        const std::string port = std::to_string(server.bound_port());
        logger.info("server", "network listener started",
                    {{"port", port}, {"version", memkv::BuildInfo::version()}});
        const memkv::Status run_status = server.run();
        signal_waiter.request_stop();
        static_cast<void>(::pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr));
        if (!run_status.ok()) {
            logger.error("server", run_status.message(),
                         {{"error_code", memkv::to_string(*run_status.error_code())}});
            return 1;
        }
        const memkv::Status closed = persistent_store->close();
        if (!closed.ok()) {
            logger.error("server", closed.message(),
                         {{"error_code", memkv::to_string(*closed.error_code())}});
            return 1;
        }
        logger.info("server", "shutdown complete");
        return 0;
    } catch (const std::exception& exception) {
        bootstrap_logger.error("server", "unexpected startup failure",
                               {{"error_code", "internal_error"},
                                {"detail", exception.what()}});
        return 70;
    } catch (...) {
        bootstrap_logger.error("server", "unknown startup failure",
                               {{"error_code", "internal_error"}});
        return 70;
    }
}
