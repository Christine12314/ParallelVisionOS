#include "protocol.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <opencv2/core.hpp>

int main(int argc, char** argv) {
    using namespace pv::ipc;
    try {
        if (argc != 2)
            throw std::invalid_argument("start this executable through WorkerPool");
        std::size_t parsed = 0;
        const std::string argument = argv[1];
        const auto delay = std::chrono::milliseconds(std::stol(argument, &parsed));
        if (parsed != argument.size() || delay.count() < 0 || delay.count() > 30000)
            throw std::invalid_argument("invalid demo delay");
        cv::setNumThreads(1);
        const auto ready = encode(Kind::ready, {}, {});
        std::size_t offset = 0;
        send_bytes(worker_socket, ready, offset);
        Reader reader;
        Frame frame{};
        while (reader.read(worker_socket, frame) == ReadStatus::frame) {
            auto task = parse_task(std::move(frame));
            if (delay.count())
                std::this_thread::sleep_for(delay);
            const auto result = result_frame(task.attempt, compute_tile(task));
            offset = 0;
            send_bytes(worker_socket, result, offset);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "worker: " << error.what() << '\n';
        return 1;
    }
}
