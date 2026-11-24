#pragma once

#include <chrono>
#include <future>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/exception_message.h"
#include "exec/posix_child_reaper.h"
#include "test_assert.h"

inline void test_posix_child_reaper() {
    const pid_t unrelated = ::fork();
    TEST_ASSERT(unrelated >= 0);
    if (!unrelated)
        _exit(9);

    // The first child may finish before the process-wide SIGCHLD registration
    // even exists. Inserting it wakes the reaper rather than waiting for a scan.
    const pid_t quick = ::fork();
    TEST_ASSERT(quick >= 0);
    if (!quick)
        _exit(7);
    const auto child = register_posix_child(quick);
    std::promise<ProcessExitResult> first, second;
    auto first_result = first.get_future();
    auto second_result = second.get_future();
    observe_posix_child_exit(child, [&first](const ProcessExitResult& result) {
        first.set_value(result);
    });
    observe_posix_child_exit(child, [&second](const ProcessExitResult& result) {
        second.set_value(result);
    });
    TEST_ASSERT_EQ((first_result.wait_for(std::chrono::seconds(2))), (std::future_status::ready));
    TEST_ASSERT_EQ((second_result.wait_for(std::chrono::seconds(2))), (std::future_status::ready));
    TEST_ASSERT_EQ((first_result.get().exit_code), (7));
    TEST_ASSERT_EQ((second_result.get().exit_code), (7));
    for (unsigned read = 0U; read < 3U; ++read) {
        ProcessExitResult result;
        TEST_ASSERT(poll_posix_child_exit(child, &result));
        TEST_ASSERT(result.failure.empty());
        TEST_ASSERT(result.exit_code == 7 && result.signal == 0);
    }
    stop_posix_child(child); // A normal reap revokes any future group signals.
    const auto final = wait_posix_child_exit(child);
    TEST_ASSERT(final.failure.empty() && final.exit_code == 7);
    int status = 0;
    TEST_ASSERT(::waitpid(quick, &status, WNOHANG) == -1 && errno == ECHILD);
    TEST_ASSERT_EQ((::waitpid(unrelated, &status, 0)), (unrelated));
    TEST_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 9);

    // A consumed status is an error, never a fabricated successful exit.
    const auto lost = register_posix_child(unrelated);
    const auto failure = wait_posix_child_exit(lost);
    TEST_ASSERT(!failure.failure.empty());
    TEST_ASSERT_NE((failure.exit_code), (0));

    // Keep a second owned process in the root's group after its normal exit.
    // A late stop of the reaped root must never signal that old group number.
    int finish[2];
    TEST_ASSERT_EQ((::pipe(finish)), (0));
    const pid_t leader = ::fork();
    TEST_ASSERT(leader >= 0);
    if (!leader) {
        ::close(finish[1]);
        ::alarm(10U);
        if (::setpgid(0, 0) != 0)
            _exit(2);
        char byte;
        if (::read(finish[0], &byte, 1U) != 1)
            _exit(3);
        _exit(23);
    }
    TEST_ASSERT_EQ((::setpgid(leader, leader)), (0));
    const pid_t remaining = ::fork();
    TEST_ASSERT(remaining >= 0);
    if (!remaining) {
        ::alarm(10U);
        if (::setpgid(0, leader) != 0)
            _exit(2);
        for (;;)
            ::pause();
    }
    TEST_ASSERT_EQ((::setpgid(remaining, leader)), (0));
    ::close(finish[0]);
    const auto normal = register_posix_child(leader);
    const char exit_now = 'x';
    TEST_ASSERT_EQ((::write(finish[1], &exit_now, 1U)), (1));
    ::close(finish[1]);
    const auto normal_result = wait_posix_child_exit(normal);
    TEST_ASSERT(normal_result.failure.empty() && normal_result.exit_code == 23);
    stop_posix_child(normal);
    TEST_ASSERT_EQ((::waitpid(remaining, &status, WNOHANG)), (0));
    TEST_ASSERT_EQ((::kill(remaining, SIGKILL)), (0));
    TEST_ASSERT_EQ((::waitpid(remaining, &status, 0)), (remaining));

    int ready[2];
    TEST_ASSERT_EQ((::pipe(ready)), (0));
    const pid_t stubborn = ::fork();
    TEST_ASSERT(stubborn >= 0);
    if (!stubborn) {
        ::close(ready[0]);
        ::alarm(10U);
        if (::setpgid(0, 0) != 0)
            _exit(2);
        ::signal(SIGTERM, SIG_IGN);
        const char byte = 'r';
        if (::write(ready[1], &byte, 1U) != 1)
            _exit(3);
        ::close(ready[1]);
        for (;;)
            ::pause();
    }
    ::close(ready[1]);
    char byte = 0;
    TEST_ASSERT(::read(ready[0], &byte, 1U) == 1 && byte == 'r');
    ::close(ready[0]);
    const auto stopped = register_posix_child(stubborn);
    // Both waiters join the same reaper-owned stop work and result.
    auto stopping = std::async(std::launch::async, [stopped]() { stop_posix_child(stopped); });
    stop_posix_child(stopped);
    TEST_ASSERT_EQ((stopping.wait_for(std::chrono::seconds(2))), (std::future_status::ready));
    stopping.get();
    const auto killed = wait_posix_child_exit(stopped);
    TEST_ASSERT(killed.failure.empty());
    TEST_ASSERT_EQ((killed.signal), (SIGKILL));
    TEST_ASSERT_EQ((killed.exit_code), (128 + SIGKILL));
    stop_posix_child(stopped);

    // Stop can arrive before the child establishes its own process group.
    // It must use the still-owned root PID rather than signal our own group or
    // leave the child alive because killpg reports ESRCH.
    const pid_t starting = ::fork();
    TEST_ASSERT(starting >= 0);
    if (!starting) {
        ::alarm(10U);
        for (;;)
            ::pause();
    }
    const auto cancelled_start = register_posix_child(starting);
    stop_posix_child(cancelled_start);
    const auto cancelled_result = wait_posix_child_exit(cancelled_start);
    TEST_ASSERT(cancelled_result.failure.empty());
    TEST_ASSERT_EQ((cancelled_result.signal), (SIGTERM));

    // A failed observer handoff must be visible to joiners without changing
    // the immutable process exit or preventing the remaining notifications.
    int complete[2];
    TEST_ASSERT_EQ((::pipe(complete)), (0));
    const pid_t observed = ::fork();
    TEST_ASSERT(observed >= 0);
    if (!observed) {
        ::close(complete[1]);
        ::alarm(10U);
        char release;
        if (::read(complete[0], &release, 1U) != 1)
            _exit(3);
        _exit(19);
    }
    ::close(complete[0]);
    const auto delivery = register_posix_child(observed);
    observe_posix_child_exit(delivery, [](const ProcessExitResult&) {
        try {
            throw std::runtime_error("source loop handoff failed");
        } catch (...) {
            std::throw_with_nested(std::runtime_error("exit notification"));
        }
    });
    std::promise<ProcessExitResult> notified;
    auto notification = notified.get_future();
    observe_posix_child_exit(delivery, [&notified](const ProcessExitResult& result) {
        notified.set_value(result);
    });
    TEST_ASSERT_EQ((::write(complete[1], &exit_now, 1U)), (1));
    ::close(complete[1]);
    TEST_ASSERT_EQ((notification.wait_for(std::chrono::seconds(2))), (std::future_status::ready));
    TEST_ASSERT_EQ((notification.get().exit_code), (19));
    std::string handoff_failure;
    try {
        (void)wait_posix_child_exit(delivery);
    } catch (...) {
        handoff_failure = exception_message(std::current_exception());
    }
    TEST_ASSERT_NE((handoff_failure.find("exit notification")), (std::string::npos));
    TEST_ASSERT_NE((handoff_failure.find("source loop handoff failed")), (std::string::npos));
    ProcessExitResult actual;
    TEST_ASSERT(poll_posix_child_exit(delivery, &actual));
    TEST_ASSERT(actual.exit_code == 19 && actual.failure.empty());
}
