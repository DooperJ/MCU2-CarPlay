#include "audio/aac_decoder.h"
#include "common/log.h"

#include <algorithm>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

namespace carplay {

namespace {
constexpr const char* kTag = "aac";
} // namespace

AacDecoder::AacDecoder(int sample_rate, int channels) : channels_(channels) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    ctx_ = codec ? avcodec_alloc_context3(codec) : nullptr;
    pkt_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!ctx_ || !pkt_ || !frame_) {
        LOGE(kTag, "no AAC decoder available");
        avcodec_free_context(&ctx_);
        return;
    }
    // AudioSpecificConfig: object type 2 (LC, 5 bits), rate index (4), channels (4), 3 zero bits.
    const unsigned rate_index = sample_rate == 44100 ? 4 : 3;
    const unsigned asc = (2u << 11) | (rate_index << 7) | (static_cast<unsigned>(channels) << 3);
    ctx_->extradata = static_cast<uint8_t*>(av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
    ctx_->extradata[0] = static_cast<uint8_t>(asc >> 8);
    ctx_->extradata[1] = static_cast<uint8_t>(asc);
    ctx_->extradata_size = 2;
    ctx_->sample_rate = sample_rate;
    ctx_->thread_count = 1;
    if (avcodec_open2(ctx_, codec, nullptr) < 0) {
        LOGE(kTag, "cannot open the AAC decoder");
        avcodec_free_context(&ctx_);
    }
}

AacDecoder::~AacDecoder() {
    avcodec_free_context(&ctx_);
    av_packet_free(&pkt_);
    av_frame_free(&frame_);
}

size_t AacDecoder::decode(const uint8_t* data, size_t len, std::vector<float>& out) {
    out.clear();
    if (!ctx_ || len == 0) return 0;
    in_.assign(data, data + len);
    in_.resize(len + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    pkt_->data = in_.data();
    pkt_->size = static_cast<int>(len);
    if (avcodec_send_packet(ctx_, pkt_) < 0) return 0;
    size_t frames = 0;
    while (avcodec_receive_frame(ctx_, frame_) == 0) {
        const int ch = frame_->ch_layout.nb_channels;
        if (frame_->format != AV_SAMPLE_FMT_FLTP || ch < 1) continue;
        const size_t n = static_cast<size_t>(frame_->nb_samples);
        out.resize((frames + n) * static_cast<size_t>(channels_));
        for (int c = 0; c < channels_; ++c) {
            const float* src = reinterpret_cast<const float*>(frame_->extended_data[std::min(c, ch - 1)]);
            for (size_t i = 0; i < n; ++i) out[(frames + i) * channels_ + c] = src[i];
        }
        frames += n;
    }
    return frames;
}

} // namespace carplay
