#include <iostream>
#include <string>
#include <sstream>
#include <vector>
#include <chrono>
#include <memory>

// 生成测试数据
std::vector<std::string> generate_test_data(size_t count, size_t avg_size = 100) {
    std::vector<std::string> data;
    data.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        std::string s(avg_size, 'a' + (i % 26));
        data.push_back(std::move(s));
    }
    return data;
}

// 测试方案1: 使用 += 操作符
std::string test_plus_equals(const std::vector<std::string>& data) {
    std::string result;
    for (const auto& s : data) {
        result += s;
    }
    return result;
}

// 测试方案2: 使用 append()
std::string test_append(const std::vector<std::string>& data) {
    std::string result;
    for (const auto& s : data) {
        result.append(s);
    }
    return result;
}

// 测试方案3: 预先reserve空间 + append()
std::string test_reserve_append(const std::vector<std::string>& data) {
    std::string result;
    size_t total_size = 0;
    for (const auto& s : data) {
        total_size += s.size();
    }
    result.reserve(total_size);
    
    for (const auto& s : data) {
        result.append(s);
    }
    return result;
}

// 测试方案4: 使用 stringstream
std::string test_stringstream(const std::vector<std::string>& data) {
    std::stringstream ss;
    for (const auto& s : data) {
        ss << s;
    }
    return ss.str();
}

// 测试方案5: 使用 vector<char> 作为缓冲区
std::string test_vector_buffer(const std::vector<std::string>& data) {
    size_t total_size = 0;
    for (const auto& s : data) {
        total_size += s.size();
    }
    
    std::vector<char> buffer;
    buffer.reserve(total_size);
    
    for (const auto& s : data) {
        buffer.insert(buffer.end(), s.begin(), s.end());
    }
    
    return std::string(buffer.begin(), buffer.end());
}

template<typename Func>
double measure_time(Func&& func, int iterations = 10) {
    auto start = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < iterations; ++i) {
        volatile auto result = func();  // 防止优化
        (void)result;
    }
    auto end = std::chrono::high_resolution_clock::now();
    return std::chrono::duration<double, std::milli>(end - start).count() / iterations;
}

int main() {
    std::cout << "字符串拼接性能测试\n";
    std::cout << "==================\n\n";
    
    // 测试不同规模的数据
    std::vector<size_t> test_sizes = {10, 100, 1000, 10000};
    
    for (size_t size : test_sizes) {
        std::cout << "测试数据量: " << size << " 个字符串\n";
        auto test_data = generate_test_data(size);
        
        // 测试各种方案
        auto time_plus = measure_time([&]() { return test_plus_equals(test_data); });
        auto time_append = measure_time([&]() { return test_append(test_data); });
        auto time_reserve = measure_time([&]() { return test_reserve_append(test_data); });
        auto time_ss = measure_time([&]() { return test_stringstream(test_data); });
        auto time_vector = measure_time([&]() { return test_vector_buffer(test_data); });
        
        std::cout << "  += 操作符:     " << time_plus << " ms\n";
        std::cout << "  append():      " << time_append << " ms\n";
        std::cout << "  reserve+append:" << time_reserve << " ms\n";
        std::cout << "  stringstream:  " << time_ss << " ms\n";
        std::cout << "  vector buffer: " << time_vector << " ms\n";
        
        // 计算相对性能
        double baseline = time_plus;
        std::cout << "  相对性能 (+=为基准):\n";
        std::cout << "    append:      " << (baseline / time_append) << "x\n";
        std::cout << "    reserve+app: " << (baseline / time_reserve) << "x\n";
        std::cout << "    stringstream:" << (baseline / time_ss) << "x\n";
        std::cout << "    vector buff: " << (baseline / time_vector) << "x\n";
        std::cout << "\n";
    }
    
    return 0;
}
