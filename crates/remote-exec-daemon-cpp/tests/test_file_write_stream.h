#pragma once

#include "test_transfer_lifecycle.h"

namespace file_write_stream_tests {

inline std::vector<std::uint8_t> start(const std::string& path, std::uint64_t length) {
    remote_exec::wire::FileWriteStart request;
    request.path = path;
    request.content_bytes = length;
    return remote_exec::mux::encode_envelope(
        MessageKind::FileWriteStart,
        remote_exec::id_tlv::encode(request, 0U)
    );
}

inline void install(TransferHarness& fixture, std::atomic<std::size_t>& consumed) {
    on_loop(fixture.loop, [&]() {
        fixture.consumed = [&](std::uint32_t id, std::size_t count) {
            TEST_ASSERT_EQ((id), (3U));
            consumed.fetch_add(count);
        };
        fixture.session->on_stream_opened(3U);
    });
}

inline void feed(
    TransferHarness& fixture,
    const std::vector<std::uint8_t>& bytes,
    std::size_t from,
    std::size_t length,
    std::atomic<std::size_t>&
) {
    on_loop(fixture.loop, [&]() {
        fixture.session->on_stream_data(
            3U,
            OwnedBytes(
                std::vector<std::uint8_t>(bytes.begin() + from, bytes.begin() + from + length)
            )
        );
    });
}

inline void test_every_header_cut_keeps_credits_exact_and_fin_waits_for_writes() {
    const std::string content = std::string(100U, 'x') + "é🙂\n";
    const auto prefix = start("written", content.size());
    const auto data = request_frame(MessageKind::RawData, content);
    std::vector<std::uint8_t> wire = prefix;
    wire.insert(wire.end(), data.begin(), data.end());
    // The cut covers the preface header/body and the following raw header.
    // The suffix can contain the complete preface plus already pushed data.
    for (std::size_t cut = 0U; cut <= prefix.size() + 4U; ++cut) {
        TransferHarness fixture;
        std::atomic<std::size_t> consumed(0U);
        install(fixture, consumed);
        {
            PoolGate gate(fixture.pool, 1U);
            feed(fixture, wire, 0U, cut, consumed);
            feed(fixture, wire, cut, wire.size() - cut, consumed);
            on_loop(fixture.loop, [&]() { fixture.session->on_stream_closed(3U); });
            TEST_ASSERT(consumed.load() < wire.size());
            TEST_ASSERT(!test_fs::exists(fixture.root / "written"));
        }
        const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
        TEST_ASSERT(reply.kind == MessageKind::FileWriteResponse && reply.finish);
        fixture.drain_work();
        TEST_ASSERT_EQ((test_fs::read_file_bytes(fixture.root / "written")), (content));
        TEST_ASSERT_EQ((consumed.load()), (wire.size()));
        TEST_ASSERT_EQ((fixture.resets.load()), (0U));
    }
}

inline void test_large_raw_frame_is_consumed_before_its_final_piece() {
    TransferHarness fixture;
    std::atomic<std::size_t> consumed(0U);
    const std::string content(512U * 1024U + 17U, 'l');
    const auto metadata = start("large", content.size());
    const auto wire = request_frame(MessageKind::RawData, content);
    install(fixture, consumed);
    feed(fixture, metadata, 0U, metadata.size(), consumed);
    // The raw envelope exceeds the 256 KiB window. Early pieces must return
    // credit even while the final logical-message byte has not arrived.
    for (std::size_t offset = 0U; offset < wire.size();) {
        const auto count = std::min<std::size_t>(16U * 1024U, wire.size() - offset);
        feed(fixture, wire, offset, count, consumed);
        offset += count;
        fixture.drain_work();
        if (offset >= 128U * 1024U && offset < wire.size())
            TEST_ASSERT(consumed.load() > metadata.size());
    }
    on_loop(fixture.loop, [&]() { fixture.session->on_stream_closed(3U); });
    TEST_ASSERT_EQ(
        (fixture.reply_at(3U, __FILE__, __LINE__).kind),
        (MessageKind::FileWriteResponse)
    );
    fixture.drain_work();
    TEST_ASSERT_EQ((test_fs::read_file_bytes(fixture.root / "large")), (content));
    TEST_ASSERT_EQ((consumed.load()), (metadata.size() + wire.size()));
}

inline void test_fin_must_match_declared_content_and_complete_frame() {
    for (const bool truncated_frame : {false, true}) {
        TransferHarness fixture;
        std::atomic<std::size_t> consumed(0U);
        const auto metadata = start("partial", 5U);
        auto data = request_frame(MessageKind::RawData, "abc");
        if (truncated_frame)
            data.pop_back();
        install(fixture, consumed);
        feed(fixture, metadata, 0U, metadata.size(), consumed);
        feed(fixture, data, 0U, data.size(), consumed);
        on_loop(fixture.loop, [&]() { fixture.session->on_stream_closed(3U); });
        const auto reply = fixture.reply_at(3U, __FILE__, __LINE__);
        TEST_ASSERT(reply.kind == MessageKind::Error && reply.finish);
        const auto error = decode_tlv<remote_exec::wire::ErrorReply>(reply.body);
        TEST_ASSERT_EQ((error.code), ("bad_request"));
        TEST_ASSERT_EQ(
            (extension_string(error.details, "reason")),
            (truncated_frame ? "invalid_file_stream" : "file_write_length")
        );
        fixture.drain_work();
        TEST_ASSERT_EQ((consumed.load()), (metadata.size() + data.size()));
    }
}

inline void test_cancelled_waiting_open_never_creates_a_file() {
    TransferHarness fixture(1U);
    std::atomic<std::size_t> consumed(0U);
    const auto metadata = start("cancelled", 0U);
    install(fixture, consumed);
    {
        PoolGate gate(fixture.pool, 1U);
        TEST_ASSERT(fixture.pool.post([]() {}));
        feed(fixture, metadata, 0U, metadata.size(), consumed);
        on_loop(fixture.loop, [&]() {
            fixture.session->on_stream_closed(3U);
            fixture.session->on_stream_reset(3U);
        });
    }
    fixture.drain_work();
    TEST_ASSERT(!test_fs::exists(fixture.root / "cancelled"));
}

} // namespace file_write_stream_tests

inline void run_file_write_stream_tests() {
    file_write_stream_tests::test_every_header_cut_keeps_credits_exact_and_fin_waits_for_writes();
    file_write_stream_tests::test_large_raw_frame_is_consumed_before_its_final_piece();
    file_write_stream_tests::test_fin_must_match_declared_content_and_complete_frame();
    file_write_stream_tests::test_cancelled_waiting_open_never_creates_a_file();
}
