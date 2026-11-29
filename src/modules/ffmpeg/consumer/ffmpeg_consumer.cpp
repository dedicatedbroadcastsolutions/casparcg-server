/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Robert Nagy, ronag89@gmail.com
 */

#include "ffmpeg_consumer.h"
#include "ffmpeg_consumer_options.h"

#include "../util/av_assert.h"
#include "../util/av_util.h"

#include <common/bit_depth.h>
#include <common/diagnostics/graph.h>
#include <common/env.h>
#include <common/executor.h>
#include <common/future.h>
#include <common/memory.h>
#include <common/scope_exit.h>
#include <common/timer.h>

#include <core/consumer/channel_info.h>
#include <core/frame/frame.h>
#include <core/video_format.h>

#if defined(__GNUC__) && __GNUC__ == 14
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/format.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/regex.hpp>
#if defined(__GNUC__) && __GNUC__ == 14
#pragma GCC diagnostic pop
#endif

#include <boost/crc.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}

#include <tbb/concurrent_queue.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_for_each.h>
#include <tbb/parallel_invoke.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace caspar { namespace ffmpeg {

// TODO multiple output files
// TODO run video filter, video encoder, audio filter, audio encoder in separate threads.
// TODO realtime with smaller buffer?

namespace {

// Removes every `metadata` option (`key=value`) and applies it to `dict`.
void take_metadata(option_list& options, AVDictionary** dict)
{
    option_list rest;

    for (auto& p : options) {
        if (p.first != "metadata") {
            rest.push_back(std::move(p));
            continue;
        }

        const auto eq = p.second.find('=');
        if (eq == std::string::npos || eq == 0) {
            CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                    << msg_info_t("invalid metadata option: " + p.second));
        }
        FF(av_dict_set(dict, p.second.substr(0, eq).c_str(), p.second.substr(eq + 1).c_str(), 0));
    }

    options = std::move(rest);
}

std::string describe_channel_layout(const AVChannelLayout& layout)
{
    char buf[128] = {};
    if (av_channel_layout_describe(&layout, buf, sizeof(buf)) < 0) {
        return "unknown";
    }
    return buf;
}

} // namespace

// One encoder fed by one output pad of a filter graph.
struct Stream
{
    std::string                     specifier; // e.g. "a:1", as in the FFmpeg CLI
    AVFilterContext*                sink  = nullptr;
    const AVCodec*                  codec = nullptr;
    std::shared_ptr<AVCodecContext> enc   = nullptr;
    AVStream*                       st    = nullptr;

    option_list           options;       // options pending until the encoder is opened
    std::set<std::string> specific_keys; // option names that came from `:a:N` rather than `:a`

    // Filter frames collected for this stream since the last encode pass.
    std::vector<std::shared_ptr<AVFrame>> pending;
    bool                                  pending_eof = false;
    bool                                  flushed     = false;

    void encode(const std::function<void(std::shared_ptr<AVPacket>)>& cb)
    {
        auto frames = std::move(pending);
        pending.clear();

        for (auto& frame : frames) {
            FF(avcodec_send_frame(enc.get(), frame.get()));
            receive_packets(cb);
        }

        if (pending_eof && !flushed) {
            flushed = true;
            FF(avcodec_send_frame(enc.get(), nullptr));
            receive_packets(cb);
        }
    }

  private:
    void receive_packets(const std::function<void(std::shared_ptr<AVPacket>)>& cb)
    {
        while (true) {
            auto pkt = alloc_packet();
            int  ret = avcodec_receive_packet(enc.get(), pkt.get());
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                return;
            }
            FF_RET(ret, "avcodec_receive_packet");
            pkt->stream_index = st->index;
            av_packet_rescale_ts(pkt.get(), enc->time_base, st->time_base);
            cb(std::move(pkt));
        }
    }
};

// One filter graph for a media type together with the streams built from each of its output pads.
// Mirrors the FFmpeg CLI, where `-filter:a asplit=2[o0][o1]` produces two independent audio streams.
struct StreamGroup
{
    AVMediaType                    type;
    std::shared_ptr<AVFilterGraph> graph  = nullptr;
    AVFilterContext*               source = nullptr;
    std::vector<Stream>            streams;

    StreamGroup(AVFormatContext*               oc,
                AVMediaType                    type,
                AVCodecID                      default_codec_id,
                const core::video_format_desc& format_desc,
                bool                           realtime,
                common::bit_depth              depth,
                option_list&                   options)
        : type(type)
    {
        const std::string type_suffix = type == AVMEDIA_TYPE_VIDEO ? ":v" : ":a";
        const std::string type_name   = type == AVMEDIA_TYPE_VIDEO ? "video" : "audio";

        // `:v` / `:a` options apply to every stream of that type; `:v:N` / `:a:N` override them.
        auto shared_options = take_options(options, type_suffix);

        auto filter_spec = take_option(shared_options, "filter").value_or("");
        if (filter_spec.empty()) {
            filter_spec = type == AVMEDIA_TYPE_VIDEO ? "null" : "anull";
        }

        AVFilterInOut* outputs = nullptr;
        AVFilterInOut* inputs  = nullptr;

        CASPAR_SCOPE_EXIT
        {
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
        };

        graph = std::shared_ptr<AVFilterGraph>(avfilter_graph_alloc(),
                                               [](AVFilterGraph* ptr) { avfilter_graph_free(&ptr); });

        if (!graph) {
            FF_RET(AVERROR(ENOMEM), "avfilter_graph_alloc");
        }

        FF(avfilter_graph_parse2(graph.get(), filter_spec.c_str(), &inputs, &outputs));

        {
            auto cur = inputs;

            if (!cur || cur->next) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter graph input count"));
            }

            if (avfilter_pad_get_type(cur->filter_ctx->input_pads, cur->pad_idx) != type) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t() << boost::errinfo_errno(EINVAL)
                                                        << msg_info_t("invalid filter input media type"));
            }

            if (type == AVMEDIA_TYPE_VIDEO) {
                const auto sar = boost::rational<int>(format_desc.square_width, format_desc.square_height) /
                                 boost::rational<int>(format_desc.width, format_desc.height);

                const auto pix_fmt = (depth == common::bit_depth::bit8) ? AV_PIX_FMT_BGRA : AV_PIX_FMT_BGRA64LE;

                auto args = (boost::format("video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:sar=%d/%d:frame_rate=%d/%d") %
                             format_desc.width % format_desc.height % pix_fmt % format_desc.duration %
                             (format_desc.time_scale * format_desc.field_count) % sar.numerator() % sar.denominator() %
                             (format_desc.framerate.numerator() * format_desc.field_count) %
                             format_desc.framerate.denominator())
                                .str();
                auto name = (boost::format("in_%d") % 0).str();

                FF(avfilter_graph_create_filter(
                    &source, avfilter_get_by_name("buffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
            } else {
                auto args = (boost::format("time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%#x") % 1 %
                             format_desc.audio_sample_rate % format_desc.audio_sample_rate % AV_SAMPLE_FMT_S32 %
                             get_channel_layout_mask_for_channels(format_desc.audio_channels))
                                .str();
                auto name = (boost::format("in_%d") % 0).str();

                FF(avfilter_graph_create_filter(
                    &source, avfilter_get_by_name("abuffer"), name.c_str(), args.c_str(), nullptr, graph.get()));
            }
            FF(avfilter_link(source, 0, cur->filter_ctx, cur->pad_idx));
        }

        std::vector<AVFilterInOut*> output_pads;
        for (auto cur = outputs; cur; cur = cur->next) {
            output_pads.push_back(cur);
        }

        if (output_pads.empty()) {
            CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                   << boost::errinfo_errno(EINVAL)
                                   << msg_info_t("filter graph has no " + type_name + " output pads (-filter" +
                                                 type_suffix + " " + filter_spec + ")"));
        }

        // One stream per unconnected output pad, in pad order.
        for (std::size_t n = 0; n < output_pads.size(); ++n) {
            const auto cur = output_pads[n];

            Stream stream;
            stream.specifier = type_suffix.substr(1) + ":" + std::to_string(n);

            if (avfilter_pad_get_type(cur->filter_ctx->output_pads, cur->pad_idx) != type) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                       << boost::errinfo_errno(EINVAL)
                                       << msg_info_t("filter graph output pad " + std::to_string(n) + " (" +
                                                     stream.specifier + ") is not " + type_name));
            }

            auto specific_options = take_options(options, type_suffix + ":" + std::to_string(n));
            for (auto& p : specific_options) {
                stream.specific_keys.insert(p.first);
            }
            stream.options = shared_options;
            stream.options.insert(stream.options.end(),
                                  std::make_move_iterator(specific_options.begin()),
                                  std::make_move_iterator(specific_options.end()));

            const auto codec_name = take_option(stream.options, "codec");
            stream.codec =
                codec_name ? avcodec_find_encoder_by_name(codec_name->c_str()) : avcodec_find_encoder(default_codec_id);

            if (!stream.codec) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                       << boost::errinfo_errno(EINVAL)
                                       << boost::errinfo_api_function("avcodec_find_encoder")
                                       << msg_info_t("encoder not found for stream " + stream.specifier +
                                                     (codec_name ? ": " + *codec_name : std::string())));
            }

            if (stream.codec->type != type) {
                CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                       << boost::errinfo_errno(EINVAL)
                                       << msg_info_t(std::string(stream.codec->name) + " is not a " + type_name +
                                                     " encoder (stream " + stream.specifier + ")"));
            }

            const auto sink_name = "out_" + std::to_string(n);
            if (type == AVMEDIA_TYPE_VIDEO) {
                // TODO codec->profiles
                // TODO codec->supported_framerates
                stream.sink = create_buffersink(
                    graph.get(), sink_name.c_str(), get_supported_pixel_formats(nullptr, stream.codec));
            } else {
                // TODO codec->profiles
                stream.sink = create_abuffersink(graph.get(),
                                                 sink_name.c_str(),
                                                 get_supported_sample_formats(nullptr, stream.codec),
                                                 get_supported_sample_rates(nullptr, stream.codec),
                                                 get_supported_channel_layouts(nullptr, stream.codec));
            }

            FF(avfilter_link(cur->filter_ctx, cur->pad_idx, stream.sink, 0));

            streams.push_back(std::move(stream));
        }

        FF(avfilter_graph_config(graph.get(), nullptr));

        for (auto& stream : streams) {
            open_stream(oc, stream, realtime, type_suffix, options);
        }
    }

    // Feeds frame N (or EOF) into the filter graph and collects every filtered frame that each
    // output pad can already deliver. Must not run concurrently with other graph access.
    void push(const std::tuple<core::const_frame, std::int64_t, std::int64_t>& data,
              const core::video_format_desc&                                   format_desc)
    {
        const auto& [in_frame, video_pts, audio_pts] = data;

        if (in_frame) {
            std::shared_ptr<AVFrame> frame;
            if (type == AVMEDIA_TYPE_VIDEO) {
                frame      = make_av_video_frame(in_frame, format_desc);
                frame->pts = video_pts;
            } else {
                frame      = make_av_audio_frame(in_frame, format_desc);
                frame->pts = audio_pts;
            }
            FF(av_buffersrc_write_frame(source, frame.get()));
        } else {
            FF(av_buffersrc_close(source, AV_NOPTS_VALUE, 0));
        }

        for (auto& stream : streams) {
            while (!stream.pending_eof) {
                auto frame = alloc_frame();
                int  ret   = av_buffersink_get_frame(stream.sink, frame.get());
                if (ret == AVERROR(EAGAIN)) {
                    break;
                }
                if (ret == AVERROR_EOF) {
                    stream.pending_eof = true;
                    break;
                }
                FF_RET(ret, "av_buffersink_get_frame");
                stream.pending.push_back(std::move(frame));
            }
        }
    }

    // Encodes the collected frames of every stream. Encoders are independent, so they run in
    // parallel; packets of one stream are still produced in order.
    void encode(const std::function<void(std::shared_ptr<AVPacket>)>& cb)
    {
        if (streams.size() == 1) {
            streams.front().encode(cb);
            return;
        }
        tbb::parallel_for_each(streams.begin(), streams.end(), [&](Stream& stream) { stream.encode(cb); });
    }

    void send(const std::tuple<core::const_frame, std::int64_t, std::int64_t>& data,
              const core::video_format_desc&                                   format_desc,
              const std::function<void(std::shared_ptr<AVPacket>)>&            cb)
    {
        push(data, format_desc);
        encode(cb);
    }

  private:
    static void open_stream(AVFormatContext*   oc,
                            Stream&            stream,
                            bool               realtime,
                            const std::string& type_suffix,
                            option_list&       unused_options)
    {
        stream.st = avformat_new_stream(oc, nullptr);
        if (!stream.st) {
            FF_RET(AVERROR(ENOMEM), "avformat_new_stream");
        }

        stream.enc = std::shared_ptr<AVCodecContext>(avcodec_alloc_context3(stream.codec),
                                                     [](AVCodecContext* ptr) { avcodec_free_context(&ptr); });

        if (!stream.enc) {
            FF_RET(AVERROR(ENOMEM), "avcodec_alloc_context3")
        }

        auto& enc  = *stream.enc;
        auto  sink = stream.sink;
        auto  st   = stream.st;

        if (stream.codec->type == AVMEDIA_TYPE_VIDEO) {
            st->time_base = av_inv_q(av_buffersink_get_frame_rate(sink));

            // Ensure the frame_rate is set in a way that rtmp will find it
            st->avg_frame_rate = av_buffersink_get_frame_rate(sink);

            enc.width               = av_buffersink_get_w(sink);
            enc.height              = av_buffersink_get_h(sink);
            enc.framerate           = av_buffersink_get_frame_rate(sink);
            enc.sample_aspect_ratio = av_buffersink_get_sample_aspect_ratio(sink);
            enc.time_base           = st->time_base;
            enc.pix_fmt             = static_cast<AVPixelFormat>(av_buffersink_get_format(sink));
        } else {
            st->time_base = {1, av_buffersink_get_sample_rate(sink)};

            enc.sample_fmt  = static_cast<AVSampleFormat>(av_buffersink_get_format(sink));
            enc.sample_rate = av_buffersink_get_sample_rate(sink);
            enc.time_base   = st->time_base;

            FF(av_buffersink_get_ch_layout(sink, &enc.ch_layout));
        }

        if (realtime && stream.codec->capabilities & AV_CODEC_CAP_SLICE_THREADS) {
            enc.thread_type = FF_THREAD_SLICE;
        }

        if (oc->oformat->flags & AVFMT_GLOBALHEADER) {
            enc.flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }

        take_metadata(stream.options, &st->metadata);

        auto dict = to_dict(to_option_map(stream.options));
        CASPAR_SCOPE_EXIT { av_dict_free(&dict); };

        const int ret = avcodec_open2(&enc, stream.codec, &dict);
        if (ret < 0) {
            auto info = std::string("failed to open encoder ") + stream.codec->name + " for stream " + stream.specifier;
            if (stream.codec->type == AVMEDIA_TYPE_AUDIO) {
                info += " (" + describe_channel_layout(enc.ch_layout) + ", " + std::to_string(enc.sample_rate) +
                        " Hz, " + av_get_sample_fmt_name(enc.sample_fmt) + ")";
            }
            CASPAR_THROW_EXCEPTION(ffmpeg_error_t()
                                   << boost::errinfo_api_function("avcodec_open2") << ffmpeg_errn_info(ret)
                                   << boost::errinfo_errno(AVUNERROR(ret)) << msg_info_t(info));
        }

        for (auto& p : to_map(&dict)) {
            const auto suffix = stream.specific_keys.count(p.first) ? ":" + stream.specifier : type_suffix;
            unused_options.emplace_back(p.first + suffix, p.second);
        }

        // Carries initial_padding/trailing_padding so receivers can compensate encoder delay exactly.
        FF(avcodec_parameters_from_context(st->codecpar, &enc));

        if (stream.codec->type == AVMEDIA_TYPE_AUDIO &&
            !(stream.codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE)) {
            av_buffersink_set_frame_size(sink, enc.frame_size);
        }
    }
};

struct ffmpeg_consumer : public core::frame_consumer
{
    core::monitor::state    state_;
    mutable std::mutex      state_mutex_;
    int                     channel_index_ = -1;
    core::video_format_desc format_desc_;
    bool                    realtime_ = false;
    std::int64_t            video_pts = 0;
    std::int64_t            audio_pts = 0;

    spl::shared_ptr<diagnostics::graph> graph_;

    std::string path_;
    std::string args_;

    std::exception_ptr exception_;
    std::mutex         exception_mutex_;

    tbb::concurrent_bounded_queue<std::tuple<core::const_frame, std::int64_t, std::int64_t>> frame_buffer_;
    std::thread                                                                              frame_thread_;

    common::bit_depth depth_;

  public:
    ffmpeg_consumer(std::string path, std::string args, bool realtime, common::bit_depth depth)
        : channel_index_([&] {
            boost::crc_16_type result;
            result.process_bytes(path.data(), path.length());
            return result.checksum();
        }())
        , realtime_(realtime)
        , path_(std::move(path))
        , args_(std::move(args))
        , depth_(depth)
    {
        state_["file/path"] = u8(path_);

        frame_buffer_.set_capacity(realtime_ ? 1 : 64);

        diagnostics::register_graph(graph_);
        graph_->set_color("frame-time", diagnostics::color(0.1f, 1.0f, 0.1f));
        graph_->set_color("dropped-frame", diagnostics::color(0.3f, 0.6f, 0.3f));
        graph_->set_color("input", diagnostics::color(0.7f, 0.4f, 0.4f));
    }

    ~ffmpeg_consumer()
    {
        if (frame_thread_.joinable()) {
            frame_buffer_.push({core::const_frame{}, -1, -1});
            frame_thread_.join();
        }
    }

    // frame consumer

    void initialize(const core::video_format_desc& format_desc,
                    const core::channel_info&      channel_info,
                    int                            port_index) override
    {
        if (frame_thread_.joinable()) {
            CASPAR_THROW_EXCEPTION(invalid_operation() << msg_info("Cannot reinitialize ffmpeg-consumer."));
        }

        format_desc_   = format_desc;
        channel_index_ = channel_info.index;

        graph_->set_text(print());

        frame_thread_ = std::thread([=, this] {
            try {
                auto options = parse_options(args_);

                boost::filesystem::path full_path = path_;

                static boost::regex prot_exp("^.+:.*");
                if (!boost::regex_match(path_, prot_exp)) {
                    if (!full_path.is_absolute()) {
                        full_path = u8(env::media_folder()) + path_;
                    }

                    // TODO -y?
                    if (boost::filesystem::exists(full_path)) {
                        boost::filesystem::remove(full_path);
                    }

                    boost::filesystem::create_directories(full_path.parent_path());
                }

                AVFormatContext* oc = nullptr;

                {
                    const auto format = take_option(options, "format").value_or("");

                    FF(avformat_alloc_output_context2(
                        &oc, nullptr, !format.empty() ? format.c_str() : nullptr, path_.c_str()));
                }

                CASPAR_SCOPE_EXIT { avformat_free_context(oc); };

                std::optional<StreamGroup> video;
                if (oc->oformat->video_codec != AV_CODEC_ID_NONE) {
                    if (oc->oformat->video_codec == AV_CODEC_ID_H264 && !has_option(options, "preset:v")) {
                        options.emplace_back("preset:v", "veryfast");
                    }
                    video.emplace(
                        oc, AVMEDIA_TYPE_VIDEO, oc->oformat->video_codec, format_desc, realtime_, depth_, options);

                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_["file/fps"] = av_q2d(av_buffersink_get_frame_rate(video->streams.front().sink));
                    }
                }

                std::optional<StreamGroup> audio;
                if (oc->oformat->audio_codec != AV_CODEC_ID_NONE) {
                    audio.emplace(
                        oc, AVMEDIA_TYPE_AUDIO, oc->oformat->audio_codec, format_desc, realtime_, depth_, options);

                    // The mpegts muxer aggregates small audio packets into one PES up to pes_payload_size
                    // (default 2930 bytes, i.e. 90-180 ms of Opus), which forces large receiver jitter
                    // buffers. Default to one PES per Opus packet unless the user chose otherwise.
                    const bool has_opus = std::any_of(audio->streams.begin(), audio->streams.end(), [](auto& s) {
                        return s.codec->id == AV_CODEC_ID_OPUS;
                    });
                    if (has_opus && std::string(oc->oformat->name) == "mpegts" &&
                        !has_option(options, "pes_payload_size")) {
                        options.emplace_back("pes_payload_size", "0");
                    }
                }

                log_streams(video, audio);

                take_metadata(options, &oc->metadata);

                if (!(oc->oformat->flags & AVFMT_NOFILE)) {
                    // TODO (fix) interrupt_cb
                    auto dict = to_dict(to_option_map(options));
                    CASPAR_SCOPE_EXIT { av_dict_free(&dict); };
                    FF(avio_open2(&oc->pb, full_path.string().c_str(), AVIO_FLAG_WRITE, nullptr, &dict));
                    options.clear();
                    for (auto& p : to_map(&dict)) {
                        options.emplace_back(p.first, p.second);
                    }
                }

                {
                    // Muxer private options such as -pes_payload_size and -max_interleave_delta are
                    // consumed here (AV_OPT_SEARCH_CHILDREN), exactly as with the ffmpeg CLI.
                    auto dict = to_dict(to_option_map(options));
                    CASPAR_SCOPE_EXIT { av_dict_free(&dict); };
                    FF(avformat_write_header(oc, &dict));
                    options.clear();
                    for (auto& p : to_map(&dict)) {
                        options.emplace_back(p.first, p.second);
                    }
                }

                {
                    for (auto& p : options) {
                        CASPAR_LOG(warning) << print() << " Unused option " << p.first << "=" << p.second;
                    }
                }

                // A null packet that is not `end` marks the end of one channel frame's packets.
                struct packet_item
                {
                    std::shared_ptr<AVPacket> pkt;
                    bool                      end = false;
                };

                tbb::concurrent_bounded_queue<packet_item> packet_buffer;
                packet_buffer.set_capacity(realtime_ ? 1 : 128);
                auto packet_thread = std::thread([&] {
                    try {
                        CASPAR_SCOPE_EXIT
                        {
                            if (!(oc->oformat->flags & AVFMT_NOFILE)) {
                                FF(avio_closep(&oc->pb));
                            }
                        };

                        std::map<int, int64_t> count;

                        packet_item item;
                        while (true) {
                            packet_buffer.pop(item);
                            if (item.end) {
                                break;
                            }
                            if (!item.pkt) {
                                if (realtime_) {
                                    // Release this frame's packets now: drain the interleaving queue in dts
                                    // order, then flush what the muxer still buffers internally (e.g. a
                                    // partially filled mpegts audio PES). Nothing waits for the next frame.
                                    FF(av_interleaved_write_frame(oc, nullptr));
                                    FF(av_write_frame(oc, nullptr));
                                }
                                continue;
                            }
                            count[item.pkt->stream_index] += 1;
                            FF(av_interleaved_write_frame(oc, item.pkt.get()));
                        }

                        bool all_streams_written = true;
                        for (unsigned n = 0; n < oc->nb_streams; ++n) {
                            all_streams_written &= count[static_cast<int>(n)] > 0;
                        }

                        if (all_streams_written) {
                            FF(av_write_trailer(oc));
                        }

                    } catch (...) {
                        CASPAR_LOG_CURRENT_EXCEPTION();
                        // TODO
                        packet_buffer.abort();
                    }
                });
                CASPAR_SCOPE_EXIT
                {
                    if (packet_thread.joinable()) {
                        packet_buffer.push({nullptr, true});
                        packet_buffer.abort();
                        packet_thread.join();
                    }
                };

                auto packet_cb = [&](std::shared_ptr<AVPacket> pkt) { packet_buffer.push({std::move(pkt), false}); };

                std::int64_t frame_number = 0;
                while (true) {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        state_["file/frame"] = frame_number++;
                    }

                    std::tuple<core::const_frame, std::int64_t, std::int64_t> data;
                    frame_buffer_.pop(data);
                    graph_->set_value("input",
                                      static_cast<double>(frame_buffer_.size() + 0.001) / frame_buffer_.capacity());

                    // Frame N's video and every audio stream are filtered and encoded in this one pass,
                    // so all of them leave in the same latency window.
                    caspar::timer frame_timer;
                    tbb::parallel_invoke(
                        [&] {
                            if (video) {
                                video->send(data, format_desc, packet_cb);
                            }
                        },
                        [&] {
                            if (audio) {
                                audio->send(data, format_desc, packet_cb);
                            }
                        });
                    if (realtime_) {
                        packet_buffer.push({nullptr, false});
                    }
                    graph_->set_value("frame-time", frame_timer.elapsed() * format_desc.fps * 0.5);

                    if (!std::get<0>(data)) {
                        packet_buffer.push({nullptr, true});
                        break;
                    }
                }

                packet_thread.join();
            } catch (...) {
                std::lock_guard<std::mutex> lock(exception_mutex_);
                exception_ = std::current_exception();
            }
        });
    }

    std::future<bool> send(core::video_field field, core::const_frame frame) override
    {
        // TODO - field alignment

        {
            std::lock_guard<std::mutex> lock(exception_mutex_);
            if (exception_ != nullptr) {
                std::rethrow_exception(exception_);
            }
        }

        if (!frame_buffer_.try_push({frame, video_pts, audio_pts})) {
            graph_->set_tag(diagnostics::tag_severity::WARNING, "dropped-frame");
        }

        video_pts += 1;
        audio_pts += frame.audio_data().size() / format_desc_.audio_channels;

        graph_->set_value("input", static_cast<double>(frame_buffer_.size() + 0.001) / frame_buffer_.capacity());

        return make_ready_future(true);
    }

    std::wstring print() const override { return L"ffmpeg[" + u16(path_) + L"]"; }

    // e.g. "ffmpeg[udp://...] audio streams: 4 x libopus stereo 48k, frame 480, padding 120"
    void log_streams(const std::optional<StreamGroup>& video, const std::optional<StreamGroup>& audio) const
    {
        for (const auto* group : {video ? &*video : nullptr, audio ? &*audio : nullptr}) {
            if (!group) {
                continue;
            }

            std::vector<std::pair<std::string, int>> summary;
            for (auto& stream : group->streams) {
                auto description = describe(stream);
                if (!summary.empty() && summary.back().first == description) {
                    summary.back().second += 1;
                } else {
                    summary.emplace_back(std::move(description), 1);
                }
            }

            std::vector<std::string> parts;
            for (auto& p : summary) {
                parts.push_back(std::to_string(p.second) + " x " + p.first);
            }

            CASPAR_LOG(info) << print()
                             << (group->type == AVMEDIA_TYPE_VIDEO ? L" video streams: " : L" audio streams: ")
                             << u16(boost::join(parts, "; "));
        }
    }

    static std::string describe(const Stream& stream)
    {
        const auto& enc         = *stream.enc;
        std::string description = stream.codec->name;

        if (stream.codec->type == AVMEDIA_TYPE_VIDEO) {
            description += " " + std::to_string(enc.width) + "x" + std::to_string(enc.height) + " " +
                           (boost::format("%.3g") % av_q2d(enc.framerate)).str() + "fps";
        } else {
            description += " " + describe_channel_layout(enc.ch_layout) + " " +
                           (boost::format("%g") % (enc.sample_rate / 1000.0)).str() + "k";
            if (enc.frame_size > 0) {
                description += ", frame " + std::to_string(enc.frame_size);
            }
            if (enc.initial_padding > 0) {
                description += ", padding " + std::to_string(enc.initial_padding);
            }
        }

        return description;
    }

    std::wstring name() const override { return L"ffmpeg"; }

    bool has_synchronization_clock() const override { return false; }

    int index() const override { return 100000 + channel_index_; }

    core::monitor::state state() const override
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return state_;
    }
};

spl::shared_ptr<core::frame_consumer> create_consumer(const std::vector<std::wstring>&     params,
                                                      const core::video_format_repository& format_repository,
                                                      const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                                                      const core::channel_info& channel_info)
{
    if (params.size() < 2 || (!boost::iequals(params.at(0), L"STREAM") && !boost::iequals(params.at(0), L"FILE")))
        return core::frame_consumer::empty();

    auto                     path = u8(params.at(1));
    std::vector<std::string> args;
    for (auto n = 2; n < params.size(); ++n) {
        args.emplace_back(u8(params[n]));
    }
    return spl::make_shared<ffmpeg_consumer>(
        path, boost::join(args, " "), boost::iequals(params.at(0), L"STREAM"), channel_info.depth);
}

spl::shared_ptr<core::frame_consumer>
create_preconfigured_consumer(const boost::property_tree::wptree&                      ptree,
                              const core::video_format_repository&                     format_repository,
                              const std::vector<spl::shared_ptr<core::video_channel>>& channels,
                              const core::channel_info&                                channel_info)
{
    return spl::make_shared<ffmpeg_consumer>(u8(ptree.get<std::wstring>(L"path", L"")),
                                             u8(ptree.get<std::wstring>(L"args", L"")),
                                             ptree.get(L"realtime", false),
                                             channel_info.depth);
}
}} // namespace caspar::ffmpeg
