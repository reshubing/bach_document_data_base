#include <chrono>
#include <iostream>
#include <vector>
#include <numeric>
#include <algorithm>

int main() {
    const int iterations = 100000;
    std::vector<long long> times;
    
    for (int i = 0; i < iterations; ++i) {
        auto start = std::chrono::high_resolution_clock::now();
        
        // 模拟我们使用的代码
        auto now = std::chrono::system_clock::now();
        auto duration = now.time_since_epoch();
        auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
        
        auto end = std::chrono::high_resolution_clock::now();
        
        auto diff = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
        times.push_back(diff);
    }
    
    double avg_ns = std::accumulate(times.begin(), times.end(), 0.0) / times.size();
    double min_ns = *std::min_element(times.begin(), times.end());
    double max_ns = *std::max_element(times.begin(), times.end());
    
    std::cout << "时间戳生成性能测试 (" << iterations << " 次迭代):\n";
    std::cout << "平均时间: " << avg_ns << " 纳秒 (" << avg_ns/1000 << " 微秒)\n";
    std::cout << "最快时间: " << min_ns << " 纳秒\n";
    std::cout << "最慢时间: " << max_ns << " 纳秒\n";
    std::cout << "每秒可执行次数: " << (1000000000.0 / avg_ns) << "\n";
    
    return 0;
}
