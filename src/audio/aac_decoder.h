#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace carplay {

// Raw AAC-LC access units (one per RTP packet, no ADTS) to interleaved float. The iPhone sends music
// this way over Wi-Fi (stream type 102); over the cable it is LPCM.
class AacDecoder {
public:
    AacDecoder(int sample_rate, int channels);
    ~AacDecoder();
    AacDecoder(const AacDecoder&) = delete;
    AacDecoder& operator=(const AacDecoder&) = delete;

    bool ok() const { return ctx_ != nullptr; }
    // Returns the number of frames decoded into `out` (replaced), 0 if there are none.
    size_t decode(const uint8_t* data, size_t len, std::vector<float>& out);

private:
    AVCodecContext* ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    const int channels_;
    std::vector<uint8_t> in_; // with the padding libavcodec reads into
};

} // namespace carplay
