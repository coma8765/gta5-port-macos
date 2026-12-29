#pragma once
#include "scoped_growth.hpp"
#include "services/scoped_np_manager.hpp"
#include "services/scoped_user.hpp"
#include <unordered_map>
#include <vector>

namespace ps5::runtime::live_profile {
// Each guest thread may re-enter sceNpCheckCallback from a notification.
// Keep the suspended polls separate from the session's pending registrations.
class ScopedNpCallbacks {
    struct Frame {
        services::ScopedNpManager::Poll poll;
        uint64_t caller;
        ScopedNotification link;
    };
    std::unordered_map<unsigned, std::vector<Frame>> pending;
public:
    bool active() const { return !pending.empty(); }
    bool active(unsigned thread) const { return pending.contains(thread); }
    bool accepts(unsigned thread, const cpu::Registers& regs, uint64_t caller) const {
        auto it = pending.find(thread);
        return it != pending.end() && it->second.back().link.accepts(regs, caller);
    }

    // True suspends the import until its guest callback returns to the stub.
    bool advance(services::ScopedNpManager& manager, cpu::Engine& engine, unsigned thread,
                 const cpu::Registers& regs, uint64_t caller, uint64_t bottom, uint64_t top,
                 uint64_t stub, bool resume, auto executable) {
        services::ScopedNpManager::Event event;
        if (resume) {
            auto it = pending.find(thread);
            if (it == pending.end()) throw std::runtime_error("unsolicited_np_callback_return");
            auto& frame = it->second.back();
            frame.link.finish(engine.memory(), regs);
            event = frame.poll.next(manager);
            if (!event.target) {
                it->second.pop_back();
                if (it->second.empty()) pending.erase(it);
                return false;
            }
        } else {
            auto poll = manager.poll();
            event = poll.next(manager);
            if (!event.target) return false;
            pending[thread].push_back({poll, caller, {}});
        }
        if (!executable(event.target)) throw std::runtime_error("invalid_np_callback_target");
        auto& frame = pending.at(thread).back();
        frame.link.enter(engine, thread, regs, frame.caller, bottom, top, stub, event.target,
                         services::ScopedUser::initial_user, event.state, event.user);
        return true;
    }
};
}
