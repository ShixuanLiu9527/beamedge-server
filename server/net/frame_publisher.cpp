#include <utility>
#include "server/net/session.h"
#include "server/net/frame_publisher.h"

void beamedge::net::FramePublisher::SetSession(const std::shared_ptr<Session> &session)
{
    SessionChangedCallback callback;
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        this->session_ = session;
        callback = this->session_changed_callback_;
    }
    if (callback)
        callback(true);
}

void beamedge::net::FramePublisher::ResetSession(Session *expected)
{
    SessionChangedCallback callback;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        if (expected == nullptr || this->session_.lock().get() == expected)
        {
            changed = !this->session_.expired();
            this->session_.reset();
            callback = this->session_changed_callback_;
        }
    }
    if (changed && callback)
        callback(false);
}

bool beamedge::net::FramePublisher::HasSession() const
{
    std::lock_guard<std::mutex> lock(this->mut_);
    return !this->session_.expired();
}

void beamedge::net::FramePublisher::SetSessionChangedCallback(SessionChangedCallback callback)
{
    std::lock_guard<std::mutex> lock(this->mut_);
    this->session_changed_callback_ = std::move(callback);
}

void beamedge::net::FramePublisher::Publish(OutFrame frame)
{
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(this->mut_);
        session = this->session_.lock();
    }
    if (session)
        session->EnqueueData(std::move(frame));
}
