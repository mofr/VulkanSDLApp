#pragma once

#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <vulkan/vulkan.h>

/*
GPU time of the passes of a frame, from timestamp queries.

Every frame in flight has its own range of queries: begin() resets them and writes the first timestamp,
mark() writes one after each pass. The results of a frame are read when its fence has been waited for (collect()),
averaged and printed to the console every few seconds.
*/
class GpuTimer {
public:
    static constexpr uint32_t maxMarks = 8;

    GpuTimer(VkDevice device, float timestampPeriod, uint32_t framesInFlight):
        m_device(device),
        m_timestampPeriod(timestampPeriod),
        m_frames(framesInFlight)
    {
        VkQueryPoolCreateInfo createInfo {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = framesInFlight * (maxMarks + 1),
        };
        if (vkCreateQueryPool(device, &createInfo, nullptr, &m_queryPool) != VK_SUCCESS) {
            throw std::runtime_error("Failed to create timestamp query pool!");
        }
        m_lastPrint = Clock::now();
    }

    ~GpuTimer() {
        vkDestroyQueryPool(m_device, m_queryPool, nullptr);
    }

    GpuTimer(const GpuTimer&) = delete;
    GpuTimer& operator=(const GpuTimer&) = delete;

    // Outside a render pass, at the start of the frame's command buffer
    void begin(VkCommandBuffer commandBuffer, uint32_t frame) {
        Frame& f = m_frames[frame];
        f.markNames.clear();
        vkCmdResetQueryPool(commandBuffer, m_queryPool, firstQuery(frame), maxMarks + 1);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, firstQuery(frame));
    }

    // Outside a render pass: the time since the previous mark (or begin) is attributed to name
    void mark(VkCommandBuffer commandBuffer, uint32_t frame, const char* name) {
        Frame& f = m_frames[frame];
        if (f.markNames.size() == maxMarks) return;
        f.markNames.push_back(name);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, firstQuery(frame) + f.markNames.size());
    }

    // After the frame's fence has been waited for, before begin() of its next use
    void collect(uint32_t frame) {
        Frame& f = m_frames[frame];
        if (f.markNames.empty()) return;
        std::array<uint64_t, maxMarks + 1> timestamps;
        VkResult result = vkGetQueryPoolResults(
            m_device, m_queryPool, firstQuery(frame), f.markNames.size() + 1,
            sizeof(timestamps), timestamps.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT
        );
        if (result != VK_SUCCESS) return;

        if (m_sums.size() != f.markNames.size()) {
            m_sums.assign(f.markNames.size(), 0.0);
            m_names = f.markNames;
            m_count = 0;
        }
        for (size_t i = 0; i < f.markNames.size(); ++i) {
            m_sums[i] += double(timestamps[i + 1] - timestamps[i]) * m_timestampPeriod * 1e-6; // ms
        }
        ++m_count;

        auto now = Clock::now();
        double elapsed = std::chrono::duration<double>(now - m_lastPrint).count();
        if (elapsed >= printInterval) {
            print(elapsed);
            m_lastPrint = now;
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr double printInterval = 2.0; // seconds

    struct Frame {
        std::vector<const char*> markNames;
    };

    uint32_t firstQuery(uint32_t frame) const { return frame * (maxMarks + 1); }

    void print(double elapsed) {
        if (m_count == 0) return;
        double total = 0.0;
        std::cout << std::fixed << std::setprecision(2) << "GPU ms:";
        for (size_t i = 0; i < m_sums.size(); ++i) {
            double average = m_sums[i] / m_count;
            total += average;
            std::cout << " " << m_names[i] << " " << average;
            m_sums[i] = 0.0;
        }
        std::cout << " | total " << total << " | " << std::setprecision(0) << m_count / elapsed << " fps" << std::endl;
        m_count = 0;
    }

    VkDevice m_device;
    float m_timestampPeriod; // nanoseconds per tick
    VkQueryPool m_queryPool;
    std::vector<Frame> m_frames;
    std::vector<const char*> m_names;
    std::vector<double> m_sums;
    uint32_t m_count = 0;
    Clock::time_point m_lastPrint;
};
