#pragma once

#include "mux/receive_input.h"

// Uses the yamux test target's two real sans-I/O peers and shared pump helper.
// Native windows, not an application-level fake capacity, control each send.
void test_full_message_assembly_borrows_only_one_frame_and_never_double_credits() {
    using namespace remote_exec::mux;
    using remote_exec::contract::MessageKind;
    Connection client(Mode::Client), server(Mode::Server);
    std::uint32_t id = 0U;
    establish_stream(client, server, &id);
    std::size_t arrived = 0U, credited = 0U;
    ReceiveInput input(id, [&](std::uint32_t stream, std::size_t count) {
        TEST_ASSERT(stream == id && count <= arrived - credited);
        credited += count;
        TEST_ASSERT(server.consume_stream(stream, count));
    });
    const std::vector<std::uint8_t> payload(1024U * 1024U + 3U, 'm');
    const auto encoded = encode_envelope(MessageKind::FileEditRequest, payload);
    Envelope message;
    bool complete = false;
    for (std::size_t at = 0U; at < encoded.size();) {
        const auto count = std::min<std::size_t>(16U * 1024U, encoded.size() - at);
        TEST_ASSERT(client.send_window(id) >= count);
        TEST_ASSERT(client.write_stream(id, encoded.data() + at, count));
        at += count;
        pump(client, server);
        auto events = server.take_events();
        for (auto& event : events) {
            TEST_ASSERT_EQ((event.type), (EventType::StreamData));
            arrived += event.data.size();
            TEST_ASSERT(input.append(std::move(event.data)));
            const auto status = input.next(0U, &message);
            TEST_ASSERT_NE((status), (EnvelopeStatus::Invalid));
            complete = status == EnvelopeStatus::Ok;
        }
        pump(server, client);
        TEST_ASSERT(!client.failed() && !server.failed());
        TEST_ASSERT_EQ((complete), ((at == encoded.size())));
    }
    TEST_ASSERT_EQ((message.body.flatten()), (payload));
    TEST_ASSERT_EQ((message.wire_bytes), (encoded.size()));
    TEST_ASSERT_EQ((credited), (encoded.size()));
    // The consumer holds its complete frame. A fresh window can already be in
    // flight, but none of this suffix receives credit while the work is busy.
    const auto allowance = client.send_window(id);
    const std::vector<std::uint8_t> suffix(allowance, 's');
    TEST_ASSERT(client.write_stream(id, suffix.data(), suffix.size()));
    pump(client, server);
    auto events = server.take_events();
    for (auto& event : events) {
        arrived += event.data.size();
        TEST_ASSERT(input.append(std::move(event.data)));
    }
    TEST_ASSERT_EQ((client.send_window(id)), (0U));
    TEST_ASSERT_EQ((input.resident_bytes()), (encoded.size() + suffix.size()));
    const auto before = credited;
    message.body.clear();
    input.complete(message.wire_bytes);
    TEST_ASSERT_EQ((credited), (before)); // Assembly has already credited this frame.
    auto pending = input.take_raw(suffix.size());
    TEST_ASSERT_EQ((pending.size()), (suffix.size()));
    pending.clear();
    input.complete(suffix.size());
    TEST_ASSERT(credited == arrived && input.resident_bytes() == 0U);
    TEST_ASSERT_EQ((input.uncredited_bytes()), (0U));
    pump(server, client);
    TEST_ASSERT_EQ((client.send_window(id)), (YAMUX_INITIAL_WINDOW));
}

void test_raw_data_larger_than_native_window_stops_until_actual_consumer_completes() {
    using namespace remote_exec::mux;
    using remote_exec::contract::MessageKind;
    Connection client(Mode::Client), server(Mode::Server);
    std::uint32_t id = 0U;
    establish_stream(client, server, &id);
    std::size_t credited = 0U, read = 0U;
    auto input = std::make_shared<ReceiveInput>(id, [&](std::uint32_t stream, std::size_t n) {
        credited += n;
        TEST_ASSERT(server.consume_stream(stream, n));
    });
    const std::vector<std::uint8_t> payload(2U * YAMUX_INITIAL_WINDOW + 19U, 't');
    const auto encoded = encode_envelope(MessageKind::RawData, payload);
    std::size_t at = 0U;
    auto send = [&]() {
        const auto count = std::min<std::size_t>(client.send_window(id), encoded.size() - at);
        TEST_ASSERT(count);
        TEST_ASSERT(client.write_stream(id, encoded.data() + at, count));
        at += count;
        pump(client, server);
        auto events = server.take_events();
        for (auto& event : events)
            TEST_ASSERT(input->append(std::move(event.data)));
    };
    send();
    TEST_ASSERT(client.send_window(id) == 0U && credited == 0U);
    while (read < payload.size()) {
        EnvelopePiece piece;
        const auto status = input->next_data(0U, 256U * 1024U, &piece);
        if (status == EnvelopeStatus::Truncated) {
            pump(server, client);
            send();
            continue;
        }
        TEST_ASSERT_EQ((status), (EnvelopeStatus::Ok));
        TEST_ASSERT(piece.kind == MessageKind::RawData && piece.body_length == payload.size());
        TEST_ASSERT_EQ((piece.first), ((read == 0U)));
        TEST_ASSERT_EQ((piece.last), ((read + piece.body.size() == payload.size())));
        read += piece.body.size();
        const auto before = credited;
        TEST_ASSERT(input->resident_bytes() >= piece.wire_bytes);
        // Merely taking an owned piece does not release capacity or credit.
        TEST_ASSERT_EQ((credited), (before));
        piece.body.clear();
        input->complete(piece.wire_bytes);
        TEST_ASSERT_EQ((credited), (before + piece.wire_bytes));
    }
    TEST_ASSERT(read == payload.size() && credited == encoded.size());
    TEST_ASSERT(input->empty() && input->resident_bytes() == 0U);
}

void test_finite_body_checks_every_header_cut_and_fin_without_private_credit_state() {
    using namespace remote_exec::mux;
    const std::vector<std::uint8_t> payload(131U, 'f');
    const auto encoded = encode_envelope(remote_exec::contract::MessageKind::RawData, payload);
    for (std::size_t cut = 0U; cut <= encoded.size(); ++cut) {
        std::size_t credited = 0U, received = 0U;
        auto input = std::make_shared<ReceiveInput>(3U, [&](std::uint32_t, std::size_t count) {
            credited += count;
        });
        FiniteBodyInput body(input, payload.size());
        for (const auto& ends :
             {std::make_pair(std::size_t(0U), cut), std::make_pair(cut, encoded.size())}) {
            TEST_ASSERT(input->append(OwnedBytes(
                std::vector<std::uint8_t>(
                    encoded.begin() + ends.first,
                    encoded.begin() + ends.second
                )
            )));
            for (;;) {
                EnvelopePiece piece;
                const auto step = body.next(0U, 37U, &piece);
                if (step == FiniteBodyInput::Step::Waiting)
                    break;
                TEST_ASSERT_EQ((step), (FiniteBodyInput::Step::Data));
                received += piece.body.size();
                piece.body.clear();
                input->complete(piece.wire_bytes);
            }
        }
        input->finish_input();
        EnvelopePiece piece;
        TEST_ASSERT_EQ((body.next(0U, 37U, &piece)), (FiniteBodyInput::Step::End));
        TEST_ASSERT(received == payload.size() && credited == encoded.size());
    }

    const auto expect_step = [](remote_exec::contract::MessageKind kind,
                                const std::vector<std::uint8_t>& payload,
                                std::uint64_t expected,
                                FiniteBodyInput::Step wanted) {
        auto input = std::make_shared<ReceiveInput>(4U, ReceiveInput::Consume());
        FiniteBodyInput body(input, expected);
        TEST_ASSERT(input->append(OwnedBytes(encode_envelope(kind, payload))));
        EnvelopePiece piece;
        TEST_ASSERT_EQ((body.next(0U, 64U, &piece)), (wanted));
    };
    expect_step(
        remote_exec::contract::MessageKind::RawData,
        std::vector<std::uint8_t>{'x', 'y'},
        3U,
        FiniteBodyInput::Step::Data
    );
    {
        auto input = std::make_shared<ReceiveInput>(4U, ReceiveInput::Consume());
        FiniteBodyInput body(input, 3U);
        TEST_ASSERT(input->append(OwnedBytes(encode_envelope(
            remote_exec::contract::MessageKind::RawData,
            std::vector<std::uint8_t>{'x', 'y'}
        ))));
        input->finish_input();
        EnvelopePiece piece;
        TEST_ASSERT_EQ((body.next(0U, 64U, &piece)), (FiniteBodyInput::Step::Data));
        input->complete(piece.wire_bytes);
        TEST_ASSERT_EQ((body.next(0U, 64U, &piece)), (FiniteBodyInput::Step::LengthMismatch));
    }
    expect_step(
        remote_exec::contract::MessageKind::FileWriteStart,
        {},
        0U,
        FiniteBodyInput::Step::UnexpectedFrame
    );
    expect_step(
        remote_exec::contract::MessageKind::RawData,
        std::vector<std::uint8_t>{'x', 'y', 'z', 'w'},
        3U,
        FiniteBodyInput::Step::LimitExceeded
    );
}

void test_full_message_keeps_shared_retention_and_coalesces_tiny_ingress() {
    using namespace remote_exec::mux;
    using remote_exec::contract::MessageKind;
    const std::vector<std::uint8_t> payload(1024U * 1024U, 'o');
    auto wire = encode_envelope(MessageKind::FileEditRequest, payload);
    const auto backing = wire.data() + wire.size() - payload.size();
    auto marker = std::make_shared<int>(1);
    const std::weak_ptr<int> retained = marker;
    OwnedBytes bytes(std::move(wire));
    bytes.retain(marker);
    marker.reset();
    ReceiveInput input(3U, {});
    TEST_ASSERT(input.append(std::move(bytes)));
    Envelope message;
    TEST_ASSERT_EQ((input.next(0U, &message)), (EnvelopeStatus::Ok));
    TEST_ASSERT(message.body.contiguous() && message.body.front().data == backing);
    TEST_ASSERT(!retained.expired());
    message.body.clear();
    input.complete(message.wire_bytes);
    TEST_ASSERT(retained.expired());

    // A caller may resume after each byte. The assembler uses the same ingress
    // block coalescing as the whole-message reader, not one node per byte.
    const auto tiny =
        encode_envelope(MessageKind::RawData, std::vector<std::uint8_t>(65U * 1024U, 'q'));
    ReceiveInput resumed(5U, {});
    for (std::size_t at = 0U; at < tiny.size(); ++at) {
        TEST_ASSERT(resumed.append(OwnedBytes(std::vector<std::uint8_t>(1U, tiny[at]))));
        const auto status = resumed.next(0U, &message);
        TEST_ASSERT_EQ(
            (status),
            ((at + 1U == tiny.size() ? EnvelopeStatus::Ok : EnvelopeStatus::Truncated))
        );
    }
    std::size_t fragments = 0U;
    message.body.for_each([&](ByteView) { ++fragments; });
    TEST_ASSERT(fragments <= 7U);
    message.body.clear();
    resumed.complete(message.wire_bytes);
}

inline void run_receive_input_tests() {
    test_full_message_keeps_shared_retention_and_coalesces_tiny_ingress();
    test_full_message_assembly_borrows_only_one_frame_and_never_double_credits();
    test_raw_data_larger_than_native_window_stops_until_actual_consumer_completes();
    test_finite_body_checks_every_header_cut_and_fin_without_private_credit_state();
}
