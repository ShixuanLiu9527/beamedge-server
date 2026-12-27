#ifndef BEAMEDGE_NET_FRAME_PUBLISHER_H
#define BEAMEDGE_NET_FRAME_PUBLISHER_H

#include <functional>
#include <memory>
#include <mutex>
#include "server/net/frame.h"

namespace beamedge
{
    namespace net
    {
        class Session;

        /** @brief Thread-safe bridge from DSP/mock threads to the active session. */
        class FramePublisher
        {
        public:
            using SessionChangedCallback = std::function<void(bool connected)>;

            void SetSession(const std::shared_ptr<Session> &session);
            void ResetSession(Session *expected = nullptr);
            bool HasSession() const;

            /** Register a callback invoked outside the internal lock when a client connects/disconnects. */
            void SetSessionChangedCallback(SessionChangedCallback callback);

            /** Posts the frame to the session; drops it if no client is connected. */
            void Publish(OutFrame frame);

        private:
            mutable std::mutex mut_;
            std::weak_ptr<Session> session_;
            SessionChangedCallback session_changed_callback_;
        };
    }
}

#endif
