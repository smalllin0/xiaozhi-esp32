#ifndef NOTIFY_PLAYER_H_
#define NOTIFY_PLAYER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio_service.h"
#include "net/network_interface.h"

struct NotifySubtitle {
    uint32_t start_ms = 0;
    std::string text;
};

class OggDemuxer;

/// @brief 通知音频播放器（纯异步下载）
///
/// Start() 在 MyBackground 线程发起 HTTP 请求后立即返回；body 事件里做
/// Ogg 解封并把 PCM 包推入解码队列，全部在 bg 线程完成，不占用任何 task。
/// Stop() 取消在途请求。
class NotifyPlayer {
public:
    using SubtitleCallback = std::function<void(uint32_t playback_id, const std::string& text)>;
    using FinishedCallback = std::function<void(uint32_t playback_id, bool success)>;

    explicit NotifyPlayer(AudioService& audio_service);
    ~NotifyPlayer();

    bool Start(std::string audio_url, std::vector<NotifySubtitle> subtitles, uint32_t playback_id,
               SubtitleCallback subtitle_callback, FinishedCallback finished_callback);
    void Stop();
    void OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms);
    void OnPlaybackDrained();
    bool IsActive(uint32_t playback_id = 0) const;
    bool IsBusy() const;

private:
    struct Download;

    AudioService& audio_service_;
    mutable std::mutex mutex_;
    std::vector<NotifySubtitle> subtitles_;
    std::string displayed_text_;
    SubtitleCallback subtitle_callback_;
    FinishedCallback finished_callback_;
    uint32_t playback_id_ = 0;
    uint32_t last_playback_position_ms_ = 0;
    uint32_t underrun_count_ = 0;
    size_t next_subtitle_index_ = 0;
    bool active_ = false;
    bool cancelled_ = false;
    bool http_finished_ = false;
    bool stream_started_ = false;
    bool playback_drained_ = false;
    bool completion_reported_ = false;

    // 当前下载会话；在 bg 线程创建/销毁，Stop() 只置取消标志并请求 Cancel。
    std::shared_ptr<Download> download_;

    bool IsCancelled(uint32_t playback_id) const;
    FinishedCallback CompleteLocked(uint32_t& playback_id);
    void FinishDownload(const std::shared_ptr<Download>& download, bool success);
};

#endif  // NOTIFY_PLAYER_H_
