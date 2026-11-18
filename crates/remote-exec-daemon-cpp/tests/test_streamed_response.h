#pragma once

#include "test_image_limits.h"
#include "test_transfer_lifecycle.h"

void test_image_response_uses_small_independent_fragments_and_waits_for_drain() {
    std::atomic<bool> sent(false);
    bool finished = false;
    std::size_t queued = 0U;
    unsigned fragments = 0U;
    std::vector<std::uint8_t> received;
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(3U * 64U * 1024U + 17U, 0x5aU);
    TransferHarness fixture;
    image_limit_tests::write(fixture.root / "image.png", image);
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_override = [&](std::uint32_t id, OwnedBytes& bytes, bool finish) {
            TEST_ASSERT(id == 3U && !queued && !finished);
            TEST_ASSERT(bytes.size() <= 64U * 1024U);
            TEST_ASSERT(bytes.retained_size() <= 64U * 1024U);
            queued = bytes.size();
            const auto part = bytes.flatten();
            received.insert(received.end(), part.begin(), part.end());
            bytes.clear();
            ++fragments;
            finished = finish;
            sent.store(true);
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(
        3U,
        MessageKind::ImageReadRequest,
        Json{{"path", "image.png"}, {"detail", "original"}}
    );
    for (;;) {
        TEST_ASSERT(test_assert::wait_until_true(sent, 3000U));
        fixture.drain_work();
        bool done = false;
        on_loop(fixture.loop, [&]() {
            const auto before = fragments;
            // Extra writable notifications while the previous block remains
            // queued must not read another block or enqueue duplicate bytes.
            fixture.session->on_stream_writable(3U);
            TEST_ASSERT(fragments == before);
            done = finished;
            if (!done) {
                queued = 0U;
                sent.store(false);
                fixture.session->on_stream_writable(3U);
            }
        });
        if (done)
            break;
    }
    on_loop(fixture.loop, [&]() {
        MessageKind kind;
        std::vector<std::uint8_t> body;
        std::size_t consumed;
        TEST_ASSERT(remote_exec::mux::decode_envelope(received, &kind, &body, &consumed));
        TEST_ASSERT(kind == MessageKind::ImageReadResponse && consumed == received.size());
        const auto decoded = decode_tlv<remote_exec::wire::ImageReadResponse>(body);
        TEST_ASSERT(decoded.bytes == image);
        TEST_ASSERT(decoded.mime_type == "image/png");
        TEST_ASSERT(decoded.detail.has && decoded.detail.value == "original");
        TEST_ASSERT(fragments == 5U); // Small TLV header, three blocks and tail.
        TEST_ASSERT(fixture.resets.load() == 0U);
    });
}

void test_image_response_truncation_resets_instead_of_publishing_success() {
    std::atomic<bool> sent(false);
    std::size_t queued = 0U;
    unsigned fragments = 0U;
    auto image = image_limit_tests::png(1U, 1U);
    image.resize(2U * 64U * 1024U, 0x55U);
    TransferHarness fixture;
    const auto path = fixture.root / "image.png";
    image_limit_tests::write(path, image);
    on_loop(fixture.loop, [&]() {
        fixture.queued_bytes = [&](std::uint32_t id) { return id == 3U ? queued : 0U; };
        fixture.send_override = [&](std::uint32_t, OwnedBytes& bytes, bool finish) {
            TEST_ASSERT(!finish);
            ++fragments;
            queued = bytes.size();
            bytes.clear();
            sent.store(true);
            return MuxSendResult::Accepted;
        };
        fixture.session->on_stream_opened(3U);
    });
    fixture.feed(3U, MessageKind::ImageReadRequest, Json{{"path", "image.png"}});
    TEST_ASSERT(test_assert::wait_until_true(sent, 3000U));
    fixture.drain_work();
    test_fs::write_file_bytes(path, "short");
    on_loop(fixture.loop, [&]() {
        queued = 0U;
        fixture.session->on_stream_writable(3U);
    });
    fixture.drain_work();
    on_loop(fixture.loop, [&]() {
        TEST_ASSERT(fragments == 1U);
        TEST_ASSERT(fixture.resets.load() == 1U);
    });
}

class CleanupObservedResponse : public MuxRpc::Result::Producer {
public:
    explicit CleanupObservedResponse(std::shared_ptr<std::promise<std::thread::id>> done)
        : done_(std::move(done)) {}
    ~CleanupObservedResponse() override { done_->set_value(std::this_thread::get_id()); }
    MuxRpc::Result::Chunk next(std::size_t) override { return {OwnedBytes(), true}; }

private:
    std::shared_ptr<std::promise<std::thread::id>> done_;
};

void test_response_source_cleanup_remains_worker_owned_when_pool_is_full() {
    const auto destroyed = std::make_shared<std::promise<std::thread::id>>();
    auto done = destroyed->get_future();
    TransferHarness fixture(1U);
    {
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        auto result =
            MuxRpc::Result::produced(std::make_shared<CleanupObservedResponse>(destroyed));
        result.defer_cleanup(&fixture.pool);
        auto source = result.take_producer();
        on_loop(fixture.loop, [&]() { source.reset(); });
        TEST_ASSERT(done.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
    }
    TEST_ASSERT(done.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    TEST_ASSERT(done.get() != fixture.owner.get_id());
}

void run_streamed_response_tests() {
    test_image_response_uses_small_independent_fragments_and_waits_for_drain();
    test_image_response_truncation_resets_instead_of_publishing_success();
    test_response_source_cleanup_remains_worker_owned_when_pool_is_full();
}
