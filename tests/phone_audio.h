#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

// When the audio packets of a phone reach the car, as measured there (0.9.4-rc.2, December 2026).
// Music over Wi-Fi comes in batches of 420 ms. Every 30 s the car looks for networks, twice for 3.4 s: then
// batches are held back up to 842 ms, and packets get lost, two in a row on average, 0.5 % in all.
struct PhoneAudio {
    struct Packet {
        double sent = 0;    // ms, by the phone's clock
        double arrives = 0; // ms, by the car's; < 0: lost
    };
    std::vector<Packet> packets;
    double packet_ms = 0;
    int lost = 0;
    double longest_wait = 0;

    static bool scanning(double ms) {
        const double t = ms - 30000.0 * static_cast<int>(ms / 30000.0);
        return (t > 10000 && t < 13400) || (t > 20000 && t < 23400);
    }

    // `clock`: how fast the phone's clock runs, 1.0002 = 0.02 % fast
    static PhoneAudio wifi_music(double seconds, double packet_ms, double clock, uint32_t seed, double batch_ms = 420) {
        PhoneAudio a;
        a.packet_ms = packet_ms;
        std::mt19937 rng(seed);
        const auto chance = [&](double p) { return std::uniform_real_distribution<>(0, 1)(rng) < p; };
        double batch = std::uniform_real_distribution<>(0, batch_ms)(rng), last = 0;
        const int count = static_cast<int>(seconds * 1000 / packet_ms);
        bool losing = false;
        double held_until = 0;
        for (int i = 0; i < count; ++i) {
            const double sent = (i + 1) * packet_ms / clock; // complete, on the car's clock
            while (batch < sent) {
                batch += batch_ms;
                held_until = scanning(batch) && chance(0.35) ? batch + std::uniform_real_distribution<>(150, 422)(rng) : batch;
            }
            losing = scanning(batch) && chance(losing ? 0.45 : 0.012);
            Packet p{sent, losing ? -1 : std::max(held_until, last)};
            if (!losing) {
                if (last > 0) a.longest_wait = std::max(a.longest_wait, p.arrives - last);
                last = p.arrives;
            }
            a.lost += losing;
            a.packets.push_back(p);
        }
        return a;
    }

    // Evenly sent, sometimes late: over the cable up to 208 ms between two packets, in a call over Wi-Fi 86 ms.
    static PhoneAudio even(double seconds, double packet_ms, double clock, double longest, uint32_t seed, double loss = 0) {
        PhoneAudio a;
        a.packet_ms = packet_ms;
        std::mt19937 rng(seed);
        const auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<>(lo, hi)(rng); };
        double last = 0, held_until = 0;
        for (int i = 0; i < static_cast<int>(seconds * 1000 / packet_ms); ++i) {
            const double sent = (i + 1) * packet_ms / clock;
            if (sent > held_until && uniform(0, 1) < packet_ms / 5000) held_until = last + uniform(longest / 2, longest);
            Packet p{sent, std::max({sent, held_until, last})};
            if (uniform(0, 1) < loss) p.arrives = -1;
            else {
                if (last > 0) a.longest_wait = std::max(a.longest_wait, p.arrives - last);
                last = p.arrives;
            }
            a.lost += p.arrives < 0;
            a.packets.push_back(p);
        }
        return a;
    }
};
