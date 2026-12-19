#ifndef NETX_HTTP_AWAIT_H
#define NETX_HTTP_AWAIT_H

// 把异步 Http 收口成"一次同步流程"的适配辅助。
//
// 用途：ota / assets / notify 这类调用方跑在各自的 FreeRTOS task 上（不是 bg），
// 同步等待不会自锁。这里在 task 里 Start 请求、等 bg 回调收口，让这些调用方
// 无需改成回调状态机，上层 Application 编排也不用动。
//
// 禁止在 MyBackground 线程调用本辅助——等待方与回调方同线程会死锁。
// body/on_head 回调在 bg 线程执行，捕获的栈变量必须活到 Run 返回。

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

#include "net/network_interface.h"

class HttpAwait {
public:
    struct Options {
        std::function<void(const HttpHead&)> on_head;
        std::function<void(const char* data, size_t len)> on_body;
    };

    struct Result {
        bool ok{false};
        NetworkError error;
        HttpHead head;
    };

    static Result Run(Http& http, const HttpRequest& request, Options options) {
        struct Ctx {
            std::mutex mutex;
            std::condition_variable cv;
            bool done{false};
            bool failed{false};
            NetworkError error;
            HttpHead head;
        };
        auto ctx = std::make_shared<Ctx>();

        HttpEvents events;
        events.on_head = [ctx, options](const HttpHead& head) {
            {
                std::lock_guard<std::mutex> lock(ctx->mutex);
                ctx->head = head;
            }
            if (options.on_head) {
                options.on_head(head);
            }
        };
        events.on_body = options.on_body;
        events.on_done = [ctx]() {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            ctx->done = true;
            ctx->cv.notify_all();
        };
        events.on_error = [ctx](const NetworkError& error) {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            ctx->failed = true;
            ctx->error = error;
            ctx->cv.notify_all();
        };

        http.Start(request, std::move(events));

        Result result;
        std::unique_lock<std::mutex> lock(ctx->mutex);
        const int timeout_ms = request.timeout_ms > 0 ? request.timeout_ms + 2000 : 12000;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        ctx->cv.wait_until(lock, deadline, [ctx]() { return ctx->done || ctx->failed; });
        result.head = ctx->head;
        result.ok = ctx->done && !ctx->failed;
        if (ctx->failed) {
            result.error = ctx->error;
        } else if (!ctx->done) {
            result.error = NetworkError::Timeout();
        }
        return result;
    }
};

#endif  // NETX_HTTP_AWAIT_H
