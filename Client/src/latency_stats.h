#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace wellcam
{
    struct LatencySummary
    {
        size_t count = 0;
        double minMs = 0.0;
        double avgMs = 0.0;
        double p50Ms = 0.0;
        double p95Ms = 0.0;
        double maxMs = 0.0;
    };

    class LatencyWindow
    {
    public:
        explicit LatencyWindow(size_t initialCapacity = 512)
        {
            samples_.reserve(initialCapacity);
            scratch_.reserve(initialCapacity);
        }

        void Record(double ms)
        {
            if (!std::isfinite(ms) || ms < 0.0) return;
            samples_.push_back(ms);
        }

        void Reset()
        {
            samples_.clear();
        }

        size_t Count() const { return samples_.size(); }

        LatencySummary Summary() const
        {
            LatencySummary result;
            if (samples_.empty()) return result;

            scratch_.assign(samples_.begin(), samples_.end());
            std::sort(scratch_.begin(), scratch_.end());

            double sum = 0.0;
            for (double v : scratch_) sum += v;

            const size_t n = scratch_.size();
            result.count = n;
            result.minMs = scratch_.front();
            result.maxMs = scratch_.back();
            result.avgMs = sum / static_cast<double>(n);
            result.p50Ms = Percentile(scratch_, 0.50);
            result.p95Ms = Percentile(scratch_, 0.95);
            return result;
        }

    private:
        static double Percentile(const std::vector<double>& sorted, double p)
        {
            const size_t n = sorted.size();
            if (n == 0) return 0.0;
            const double rank = std::ceil(p * static_cast<double>(n));
            size_t index = rank <= 1.0 ? 0 : static_cast<size_t>(rank) - 1;
            if (index >= n) index = n - 1;
            return sorted[index];
        }

        std::vector<double> samples_;
        mutable std::vector<double> scratch_;
    };
}
