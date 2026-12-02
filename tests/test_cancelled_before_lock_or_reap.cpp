// SPDX-License-Identifier: AGPL-3.0-or-later
//
// tests/test_cancelled_before_lock_or_reap.cpp
//
// A cancellation that lands before the mutex looks for it:
//
//   CancelledBeforeLock_…  CATSERAF_DETAIL_CO_AWAIT_LOCK part 1: the state is
//                          already cancelled, so the lock op must throw
//                          operation_aborted instead of taking the lock (part 2
//                          would otherwise erase the cancellation).
//   CancelledBeforeReap_…  cancel_and_drain()'s reaper finds a waiter that its own
//                          on_cancel already moved to `cancelled` but that is still
//                          in the list: it must only drop the list's reference.
//
// The pool is read through the CATSERAF_ASYNC_MUTEX_TEST_SEAM accessors.

#ifndef CATSERAF_ASYNC_MUTEX_TEST_SEAM
#error "test_cancelled_before_lock_or_reap.cpp reads CATSERAF_ASYNC_MUTEX_TEST_SEAM accessors"
#endif

#include <gtest/gtest.h>

#include <asio/awaitable.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/system_error.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <catseraf/sync/async_mutex.hpp>

namespace {

using catseraf::sync::async_mutex;
using catseraf::sync::error;

TEST(CancelledBeforeLockOrReap, CancelledBeforeLock_ThrowsAndLeavesTheMutexFree) {
    asio::io_context ioc;
    async_mutex m;
    asio::cancellation_signal sig;
    bool threw_aborted = false;
    bool locked = false;

    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            sig.emit(asio::cancellation_type::terminal);
            try {
                CATSERAF_DETAIL_CO_AWAIT_LOCK(lock_storage, r, m, nullptr);
                locked = r.has_value();
            } catch (asio::system_error const& e) {
                threw_aborted = e.code() == asio::error::operation_aborted;
            }
        },
        asio::bind_cancellation_slot(sig.slot(), asio::detached));
    ioc.run();
    EXPECT_TRUE(threw_aborted);
    EXPECT_FALSE(locked) << "a lock op that was cancelled before it started took the lock";

    bool relocked = false;
    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            auto g = co_await m.async_lock();
            relocked = g.has_value();
        },
        asio::detached);
    ioc.restart();
    ioc.run();
    EXPECT_TRUE(relocked);
}

TEST(CancelledBeforeLockOrReap, CancelledBeforeReap_AbortsOnceAndReturnsTheRecord) {
    asio::io_context ioc;
    async_mutex m;
    asio::cancellation_signal sig;
    int aborted = 0;
    bool drain_ok = false;

    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            auto holder = co_await m.async_lock();
            EXPECT_TRUE(holder.has_value());

            asio::co_spawn(
                ioc,
                [&]() -> asio::awaitable<void> {
                    auto r = co_await m.async_lock();
                    if (!r.has_value() && r.error() == error::lock_aborted) ++aborted;
                },
                asio::bind_cancellation_slot(sig.slot(), asio::detached));
            // Let the waiter park: it draws pool slot 0.
            while (m.test_seam_waiter_pool_next() == 0U) {
                co_await asio::post(co_await asio::this_coro::executor, asio::use_awaitable);
            }

            // on_cancel wins queued -> cancelled; the record stays in the waiter list.
            sig.emit(asio::cancellation_type::total);
            asio::co_spawn(
                ioc,
                [&]() -> asio::awaitable<void> {
                    auto d = co_await m.cancel_and_drain();
                    drain_ok = d.has_value();
                },
                asio::detached);
            // Hold until the drain has reaped the cancelled waiter.
            for (int i = 0; i < 16; ++i) {
                co_await asio::post(co_await asio::this_coro::executor, asio::use_awaitable);
            }
        },
        asio::detached);
    ioc.run();

    EXPECT_EQ(aborted, 1);
    EXPECT_TRUE(drain_ok);
    EXPECT_EQ(m.test_seam_waiter_pool_next(), 1U);
    EXPECT_EQ(m.test_seam_free_list_head_slot_index(), 0U)
        << "the cancelled waiter's record did not return to the free list";
}

}  // namespace
