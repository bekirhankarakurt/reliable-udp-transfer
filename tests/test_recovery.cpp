#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "check.hpp"
#include "rudp/transfer.hpp"

namespace {

using namespace rudp;

constexpr std::uint32_t kChunk = 100;
constexpr std::uint32_t kChunks = 300;
constexpr std::uint32_t kVictim = 20;

// What the scripted link does to each DATA packet, given its chunk index and
// how many times that chunk has been sent so far (1 = first transmission).
struct Script {
    std::function<bool(std::uint32_t, unsigned)> drop = [](std::uint32_t, unsigned) { return false; };
    unsigned hold_second_copy = 0;  // deliver the victim's first retransmission after this many later packets
    bool noisy_acks = false;        // repeat every ACK and add a truncated copy
};

// Receiver and link in one object, driven by the sender's own calls. There is no
// second thread, so the order of every packet and ACK is fixed.
class ScriptedPeer final : public Channel {
public:
    explicit ScriptedPeer(Script script) : script_(std::move(script)) {}

    void send(const Datagram& datagram) override {
        const auto packet = decode_packet(datagram);
        CHECK(packet.has_value());
        if (!packet) return;
        session_ = packet->header.session;
        if (packet->header.type == PacketType::Syn) {
            reply(PacketType::SynAck, 0, {});
        } else if (packet->header.type == PacketType::Fin) {
            reply(PacketType::FinAck, 0, {});
        } else if (packet->header.type == PacketType::Data) {
            on_data(*packet);
        }
    }

    std::optional<Datagram> receive(Micros timeout) override {
        if (inbox_.empty()) {
            if (timeout > Micros::zero()) std::this_thread::sleep_for(timeout);
            return std::nullopt;
        }
        Datagram datagram = std::move(inbox_.front());
        inbox_.pop_front();
        return datagram;
    }

    std::string contents() const {
        std::string all;
        for (const auto& [seq, payload] : received_) all.append(payload.begin(), payload.end());
        return all;
    }

private:
    void on_data(const Packet& packet) {
        const std::uint32_t seq = packet.header.seq;
        const unsigned copy = ++copies_[seq];
        if (script_.hold_second_copy > 0 && seq == kVictim && copy == 2) {
            held_ = packet;
            hold_left_ = script_.hold_second_copy;
            return;
        }
        if (!script_.drop(seq, copy)) deliver(packet);
        if (held_ && --hold_left_ == 0) {
            deliver(*held_);
            held_.reset();
        }
    }

    void deliver(const Packet& packet) {
        received_[packet.header.seq] = packet.payload;
        while (received_.count(cumulative_) != 0) ++cumulative_;
        AckInfo ack;
        ack.trigger = packet.header.seq;
        for (std::uint32_t bit = 0; bit < kSackBits; ++bit) {
            if (received_.count(cumulative_ + 1 + bit) != 0) ack.sack.set(bit);
        }
        const Bytes payload = encode_ack_payload(ack);
        reply(PacketType::Ack, cumulative_, payload);
        if (script_.noisy_acks) {
            reply(PacketType::Ack, cumulative_, Bytes(payload.begin(), payload.end() - 1));
            reply(PacketType::Ack, cumulative_, payload);
        }
    }

    void reply(PacketType type, std::uint32_t seq, const Bytes& payload) {
        inbox_.push_back(encode_packet(Header{type, 0, session_, seq}, payload));
    }

    Script script_;
    std::deque<Datagram> inbox_;
    std::map<std::uint32_t, Bytes> received_;
    std::map<std::uint32_t, unsigned> copies_;
    std::optional<Packet> held_;
    unsigned hold_left_ = 0;
    std::uint32_t cumulative_ = 0;
    std::uint32_t session_ = 0;
};

// The default RTO is far longer than a test run, so any recovery that finishes
// with no timeout was driven by SACKs alone.
SenderStats run(const char* label, Script script, std::chrono::milliseconds rto = std::chrono::seconds(10),
                double ack_loss = 0.0) {
    check::TempDir dir;
    SenderOptions options;
    options.file = dir.path() / "payload.bin";
    options.chunk_size = kChunk;
    options.initial_rto = options.min_rto = options.max_rto = rto;
    options.idle_timeout = std::chrono::seconds(30);
    check::write_random_file(options.file, std::size_t{kChunk} * kChunks, 7);

    auto owned = std::make_unique<ScriptedPeer>(std::move(script));
    const ScriptedPeer& peer = *owned;
    ImpairConfig link;
    link.loss = ack_loss;
    ImpairedChannel channel(std::move(owned), link);
    const TransferResult result = send_file(channel, options);

    const SenderStats& stats = result.stats;
    std::cout << label << ": " << to_string(result.status) << " retransmits=" << stats.retransmits
              << " timeouts=" << stats.timeouts << " lost-retransmits=" << stats.lost_retransmits
              << " window-cuts=" << stats.window_cuts << std::endl;
    CHECK(result.status == Status::Ok);
    CHECK(peer.contents() == check::read_file(options.file));
    CHECK_EQ(stats.data_packets, kChunks + stats.retransmits);
    return stats;
}

void check_stats(const SenderStats& stats, std::uint64_t retransmits, std::uint64_t lost_retransmits,
                 std::uint64_t window_cuts) {
    CHECK_EQ(stats.timeouts, std::uint64_t{0});
    CHECK_EQ(stats.retransmits, retransmits);
    CHECK_EQ(stats.lost_retransmits, lost_retransmits);
    CHECK_EQ(stats.window_cuts, window_cuts);
}

Script drop_victim(unsigned copies) {
    Script script;
    script.drop = [copies](std::uint32_t seq, unsigned copy) { return seq == kVictim && copy <= copies; };
    return script;
}

void test_lost_retransmissions() {
    check_stats(run("clean link", Script{}), 0, 0, 0);
    check_stats(run("chunk lost once", drop_victim(1)), 1, 0, 1);
    check_stats(run("retransmission lost", drop_victim(2)), 2, 1, 1);
    check_stats(run("three retransmissions lost", drop_victim(4)), 4, 3, 1);

    Script burst;
    burst.drop = [](std::uint32_t seq, unsigned copy) {
        return seq >= kVictim && seq < kVictim + 5 && copy <= 2;
    };
    check_stats(run("burst lost twice", burst), 10, 5, 1);
}

void test_no_spurious_storm() {
    // Repeated and malformed ACKs carry no new evidence.
    Script noisy = drop_victim(2);
    noisy.noisy_acks = true;
    check_stats(run("noisy acks", noisy), 2, 1, 1);

    // Reordering below the loss distance is tolerated.
    Script reordered = drop_victim(1);
    reordered.hold_second_copy = 2;
    check_stats(run("retransmission reordered by 2", reordered), 1, 0, 1);

    // Declared lost, but its ACK is read in the same batch, before a copy goes out.
    reordered.hold_second_copy = 10;
    check_stats(run("retransmission reordered by 10", reordered), 1, 1, 1);

    // A delay of several windows costs one extra copy, not one per ACK.
    reordered.hold_second_copy = 100;
    check_stats(run("retransmission reordered by 100", reordered), 2, 1, 1);
}

void test_new_loss_beside_lost_retransmission() {
    // The two chunks dropped after the victim's retransmission make one ACK reveal
    // both the lost retransmission and a loss that belongs to a new episode.
    Script script;
    script.drop = [highest = std::uint32_t{0}, mark = kChunks](std::uint32_t seq, unsigned copy) mutable {
        if (seq == kVictim && copy == 2) mark = highest;
        highest = std::max(highest, seq);
        if (seq == kVictim) return copy <= 2;
        return copy == 1 && (seq == mark + 1 || seq == mark + 3);
    };
    check_stats(run("new loss in the same ack", script), 4, 1, 2);
}

void test_timer_fallback() {
    // Nothing is sent after the last chunk, so only the timer can recover it.
    Script tail;
    tail.drop = [](std::uint32_t seq, unsigned copy) { return seq == kChunks - 1 && copy <= 2; };
    const SenderStats stats = run("last chunk lost twice", tail, std::chrono::milliseconds(100));
    CHECK(stats.timeouts >= 2);
    CHECK_EQ(stats.lost_retransmits, std::uint64_t{0});
}

void test_with_ack_loss() {
    const SenderStats stats = run("20% ack loss", drop_victim(2), std::chrono::milliseconds(200), 0.20);
    CHECK(stats.lost_retransmits >= 1);
}

}  // namespace

int main() {
    test_lost_retransmissions();
    test_no_spurious_storm();
    test_new_loss_beside_lost_retransmission();
    test_timer_fallback();
    test_with_ack_loss();
    return check::finish("recovery");
}
