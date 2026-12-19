#include "notify_player.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

#include <esp_log.h>

#include "board.h"
#include "ogg_demuxer.h"

namespace {
constexpr int kHttpTimeoutMs = 5000;
const char* TAG = "NotifyPlayer";

bool IsSupportedUrl(const std::string& url) {
    return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}
}  // namespace

/// @brief 一次通知播放的异步下载会话，生命周期由 shared_ptr 持有，
/// 防止 Stop() 后迟到的 HTTP 回调访问已释放对象。
struct NotifyPlayer::Download {
    std::unique_ptr<Http> http;
    std::unique_ptr<OggDemuxer> demuxer;
    uint32_t playback_id{0};
    uint32_t media_position_ms{0};
    bool packet_error{false};
};

NotifyPlayer::NotifyPlayer(AudioService& audio_service) : audio_service_(audio_service) {}

NotifyPlayer::~NotifyPlayer() { Stop(); }

bool NotifyPlayer::Start(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                         uint32_t playback_id, SubtitleCallback subtitle_callback,
                         FinishedCallback finished_callback) {
    if (playback_id == 0 || !IsSupportedUrl(audio_url)) {
        return false;
    }

    std::stable_sort(subtitles.begin(), subtitles.end(),
                     [](const NotifySubtitle& left, const NotifySubtitle& right) {
                         return left.start_ms < right.start_ms;
                     });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_) {
            return false;
        }
        subtitles_ = std::move(subtitles);
        displayed_text_.clear();
        subtitle_callback_ = std::move(subtitle_callback);
        finished_callback_ = std::move(finished_callback);
        playback_id_ = playback_id;
        last_playback_position_ms_ = 0;
        underrun_count_ = 0;
        next_subtitle_index_ = 0;
        active_ = true;
        cancelled_ = false;
        http_finished_ = false;
        stream_started_ = false;
        playback_drained_ = false;
        completion_reported_ = false;
    }

    auto download = std::make_shared<Download>();
    download->playback_id = playback_id;
    download->http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!download->http) {
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false;
        return false;
    }
    download_ = download;

    HttpRequest request;
    request.method = "GET";
    request.url = std::move(audio_url);
    request.timeout_ms = kHttpTimeoutMs;
    request.headers.push_back({"Accept", "audio/ogg, application/ogg"});
    request.headers.push_back({"Accept-Encoding", "identity"});

    auto self = this;
    HttpEvents events;

    events.on_head = [self, download](const HttpHead& head) {
        if (head.status_code < 200 || head.status_code >= 300 ||
            self->IsCancelled(download->playback_id)) {
            ESP_LOGE(TAG, "Notification HTTP status failed: %d", head.status_code);
            download->http->Cancel();
            self->FinishDownload(download, false);
            return;
        }
        download->demuxer = std::make_unique<OggDemuxer>();
        download->demuxer->OnPacket(
            [self, download](const uint8_t* data, int sample_rate, int frame_duration_ms,
                             size_t size) {
                if (download->packet_error || self->IsCancelled(download->playback_id)) {
                    download->packet_error = true;
                    return;
                }

                auto packet = std::make_unique<AudioStreamPacket>();
                packet->sample_rate = sample_rate;
                packet->frame_duration = frame_duration_ms;
                packet->playback_id = download->playback_id;
                packet->media_position_ms = download->media_position_ms;
                packet->payload.assign(data, data + size);

                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    if (self->cancelled_ || !self->active_ ||
                        download->playback_id != self->playback_id_) {
                        download->packet_error = true;
                        return;
                    }
                    self->playback_drained_ = false;
                }

                if (!self->audio_service_.PushPacketToDecodeQueue(std::move(packet), false)) {
                    download->packet_error = true;
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->stream_started_ = true;
                }
                download->media_position_ms += frame_duration_ms;
            });
    };

    events.on_body = [self, download](const char* data, size_t len) {
        if (download->packet_error || self->IsCancelled(download->playback_id) ||
            !download->demuxer) {
            return;
        }
        download->demuxer->Process(reinterpret_cast<const uint8_t*>(data), len);
        if (download->demuxer->HasError()) {
            download->packet_error = true;
        }
    };

    events.on_done = [self, download]() {
        if (download->packet_error || self->IsCancelled(download->playback_id) ||
            !download->demuxer) {
            self->FinishDownload(download, false);
            return;
        }
        bool ok = download->demuxer->Finish();
        if (!ok) {
            ESP_LOGE(TAG, "Notification Ogg stream ended before a complete audio stream");
        }
        self->FinishDownload(download, ok);
    };

    events.on_error = [self, download](const NetworkError& error) {
        if (!self->IsCancelled(download->playback_id)) {
            ESP_LOGE(TAG, "Notification HTTP failed: %s", error.ToString().c_str());
        }
        self->FinishDownload(download, false);
    };

    download->http->Start(request, std::move(events));
    return true;
}

void NotifyPlayer::FinishDownload(const std::shared_ptr<Download>& download, bool success) {
    FinishedCallback callback;
    uint32_t completed_playback_id = 0;
    bool report_success = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (download->playback_id != playback_id_ || !active_) {
            return;
        }
        if (download_.get() == download.get()) {
            download_.reset();
        }
        if (!cancelled_ && active_) {
            if (!success) {
                callback = CompleteLocked(completed_playback_id);
            } else {
                http_finished_ = true;
                if (playback_drained_) {
                    callback = CompleteLocked(completed_playback_id);
                    report_success = true;
                }
            }
        }
    }
    if (callback) {
        callback(completed_playback_id, report_success);
    }
}

void NotifyPlayer::Stop() {
    std::shared_ptr<Download> download;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        active_ = false;
        subtitles_.clear();
        subtitle_callback_ = nullptr;
        finished_callback_ = nullptr;
        download = download_;
        download_.reset();
    }
    if (download && download->http) {
        download->http->Cancel();
    }
}

bool NotifyPlayer::IsActive(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && (playback_id == 0 || playback_id == playback_id_);
}

bool NotifyPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

bool NotifyPlayer::IsCancelled(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_ || !active_ || playback_id != playback_id_;
}

void NotifyPlayer::OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms) {
    SubtitleCallback callback;
    std::string text;
    bool subtitle_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || playback_id != playback_id_) {
            return;
        }
        last_playback_position_ms_ = media_position_ms;
        while (next_subtitle_index_ < subtitles_.size() &&
               subtitles_[next_subtitle_index_].start_ms <= media_position_ms) {
            text = subtitles_[next_subtitle_index_].text;
            ++next_subtitle_index_;
            subtitle_changed = true;
        }
        if (!subtitle_changed || text == displayed_text_) {
            return;
        }
        displayed_text_ = text;
        callback = subtitle_callback_;
    }
    if (callback) {
        callback(playback_id, text);
    }
}

NotifyPlayer::FinishedCallback NotifyPlayer::CompleteLocked(uint32_t& playback_id) {
    if (completion_reported_ || !active_) {
        return nullptr;
    }
    completion_reported_ = true;
    active_ = false;
    playback_id = playback_id_;
    return finished_callback_;
}

void NotifyPlayer::OnPlaybackDrained() {
    FinishedCallback callback;
    uint32_t playback_id = 0;
    uint32_t underrun_count = 0;
    uint32_t media_position_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) {
            return;
        }
        playback_drained_ = true;
        if (http_finished_) {
            callback = CompleteLocked(playback_id);
        } else if (stream_started_) {
            underrun_count = ++underrun_count_;
            media_position_ms = last_playback_position_ms_;
        }
    }
    if (underrun_count != 0) {
        ESP_LOGW(TAG, "Notification playback underrun #%lu at %lu ms",
                 static_cast<unsigned long>(underrun_count),
                 static_cast<unsigned long>(media_position_ms));
    }
    if (callback) {
        callback(playback_id, true);
    }
}
