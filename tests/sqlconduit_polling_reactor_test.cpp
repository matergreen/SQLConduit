#include "../src/driver/polling_async_reactor.h"
#include <future>
#include <iostream>
#include <stdexcept>

int main() {
    using Reactor = sqlconduit::driver::detail::PollingAsyncReactor;
    try {
        std::vector<int> order;
        std::promise<void> complete;
        auto done = complete.get_future();
        int turns = 0;
        std::promise<void> pendingComplete;
        auto pendingDone = pendingComplete.get_future();
        int polls = 0;
        Reactor reactor(1);
        if (!reactor.enqueuePoll([&] {
            if (++turns == 1) {
                order.push_back(1);
                if (!reactor.enqueue([&] { order.push_back(2); return true; }))
                    throw std::runtime_error("cannot enqueue sibling");
                return Reactor::Result::Ready;
            }
            order.push_back(3);
            complete.set_value();
            return Reactor::Result::Complete;
        })) throw std::runtime_error("cannot enqueue ready operation");
        if (done.wait_for(std::chrono::seconds(5)) != std::future_status::ready ||
            order != std::vector<int>{1,2,3}) throw std::runtime_error("ready operation must yield fairly");
        reactor.enqueuePoll([&] {
            if (++polls < 3) return Reactor::Result::Pending;
            pendingComplete.set_value();
            return Reactor::Result::Complete;
        });
        if (pendingDone.wait_for(std::chrono::seconds(5)) != std::future_status::ready || polls != 3)
            throw std::runtime_error("pending vendor operation must be polled again");
        if (reactor.enqueue({}) || reactor.enqueuePoll({})) throw std::runtime_error("empty task accepted");
        std::cout << "Polling readiness and fair continuation passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
