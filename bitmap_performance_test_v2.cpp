#include <iostream>
#include <vector>
#include <random>
#include <chrono>
#include <cstdint>
#include <bitset>
#include <algorithm>
#include <immintrin.h>  // for PEXT instruction

// 直接实现bitmap操作，避免依赖复杂的头文件
namespace bitmap_util {

    // res = src | dst
    void bitmap_or(const std::vector<uint64_t>& src, const std::vector<uint64_t>& dst, std::vector<uint64_t>& res) {
        for (size_t i = 0; i < src.size(); ++i) {
            res[i] = src[i] | dst[i];
        }
    }

    // res = dst - src (带借位，从后往前计算)
    void bitmap_sub(const std::vector<uint64_t>& src, const std::vector<uint64_t>& dst, std::vector<uint64_t>& res) {
        uint64_t borrow = 0;
        size_t len = src.size();
        for (int i = len - 1; i >= 0; i--) {
            if (dst[i] >= src[i] + borrow) {
                res[i] = dst[i] - (src[i] + borrow);
                borrow = 0;
            } else {
                res[i] = dst[i] - (src[i] + borrow);
                borrow = 1;
            }
        }
    }

    // 超级合并操作：在一个循环中执行所有bitmap操作 + PEXT
    uint32_t bitmap_super_combined(const std::vector<uint64_t>& bitmap_x_include_null,
                                  std::vector<uint64_t>& bitmap_mask_high,
                                  const std::vector<uint64_t>& bitmap_mask_low,
                                  std::vector<uint64_t>& bitmap_lca) {
        bitmap_lca.clear();
        uint64_t dst_buf = 0;
        uint64_t global_offset = 0;

        size_t len = bitmap_x_include_null.size();
        uint64_t borrow = 0;

        // 从后往前遍历（bitmap_sub需要这样做）
        for (int i = len - 1; i >= 0; i--) {
            // 1. bitmap_x_include_null | bitmap_mask_high
            uint64_t step1 = bitmap_x_include_null[i] | bitmap_mask_high[i];

            // 2. step1 - bitmap_mask_low (带借位)
            uint64_t step2 = bitmap_mask_low[i] - (step1 + borrow);
            if (bitmap_mask_low[i] >= step1 + borrow) {
                borrow = 0;
            } else {
                borrow = 1;
            }

            // 3. step2 | bitmap_x_include_null -> 最终的temp_res[i]
            uint64_t temp_res_i = step2 | bitmap_x_include_null[i];

            // 现在对temp_res_i执行PEXT操作
            uint64_t src_block = temp_res_i;
            uint64_t mask_block = bitmap_mask_high[i];  // 使用bitmap_mask_high作为PEXT的mask
            if (mask_block == 0) continue; // 掩码块为0，无提取位

            // 使用真实的PEXT指令
            uint64_t tmp_ext = _pext_u64(src_block, mask_block);
            // 统计掩码块置1位数量
            uint32_t bit_count = _mm_popcnt_u64(mask_block);
            // 计算本地偏移
            uint32_t local_offset = global_offset % 64;

            // 拼接结果到dst
            if (local_offset + bit_count <= 64) {
                // 不跨dst块
                dst_buf |= (tmp_ext << local_offset);
            } else {
                // 跨dst块，先存当前块，再处理高位
                uint32_t low_bits = 64 - local_offset;
                dst_buf |= (tmp_ext << local_offset);
                bitmap_lca.push_back(dst_buf);
                dst_buf = tmp_ext >> low_bits;
            }

            // 更新全局参数
            global_offset += bit_count;

            // 处理特殊情况，如果此时正好满64位，就把dst_buf放进dst中
            if (global_offset % 64 == 0) {
                bitmap_lca.push_back(dst_buf);
                dst_buf = 0;
            }
        }

        // 处理最后剩余的dst_buf
        if (global_offset % 64 != 0) {
            bitmap_lca.push_back(dst_buf);
        }

        // 输入是一长串bitmap，像src是src0 src1 src2...
        // 但是dst是dst(n) dst(n-1) ... dst2 dst1 dst0，所以需要做一个翻转反过来
        std::reverse(bitmap_lca.begin(), bitmap_lca.end());

        return bitmap_lca.size();
    }

    // 使用真实的PEXT指令的bitmap_pext实现
    uint32_t bitmap_pext(const std::vector<uint64_t>& src, const std::vector<uint64_t>& mask, std::vector<uint64_t>& dst) {
        dst.clear();
        uint64_t dst_buf = 0;
        uint64_t global_offset = 0;
        uint32_t src_blocks = src.size();
        uint32_t mask_blocks = mask.size();
        uint32_t max_blocks = (src_blocks > mask_blocks) ? src_blocks : mask_blocks;

        for (int i = max_blocks - 1; i >= 0; --i) {
            // 获取当前块的src和mask数据（超出长度则为0）
            uint64_t src_block = (i < src_blocks) ? src[i] : 0;
            uint64_t mask_block = (i < mask_blocks) ? mask[i] : 0;
            if (mask_block == 0) continue; // 掩码块为0，无提取位

            // 使用真实的PEXT指令
            uint64_t tmp_ext = _pext_u64(src_block, mask_block);
            // 统计掩码块置1位数量
            uint32_t bit_count = _mm_popcnt_u64(mask_block);
            // 计算本地偏移
            uint32_t local_offset = global_offset % 64;

            // 拼接结果到dst
            if (local_offset + bit_count <= 64) {
                // 不跨dst块
                dst_buf |= (tmp_ext << local_offset);
            } else {
                // 跨dst块，先存当前块，再处理高位
                uint32_t low_bits = 64 - local_offset;
                dst_buf |= (tmp_ext << local_offset);
                dst.push_back(dst_buf);
                dst_buf = tmp_ext >> low_bits;
            }

            // 更新全局参数
            global_offset += bit_count;

            // 处理特殊情况，如果此时正好满64位，就把dst_buf放进dst中
            if (global_offset % 64 == 0) {
                dst.push_back(dst_buf);
                dst_buf = 0;
            }
        }

        // 处理最后剩余的dst_buf
        if (global_offset % 64 != 0) {
            dst.push_back(dst_buf);
        }

        // 输入是一长串bitmap，像src是src0 src1 src2...
        // 但是dst是dst(n) dst(n-1) ... dst2 dst1 dst0，所以需要做一个翻转反过来
        std::reverse(dst.begin(), dst.end());

        return dst.size();
    }

}

// 合并操作：在一个循环中执行所有三个操作
void bitmap_combined_operations(const std::vector<uint64_t>& bitmap_x_include_null,
                               std::vector<uint64_t>& bitmap_mask_high,
                               const std::vector<uint64_t>& bitmap_mask_low,
                               std::vector<uint64_t>& temp_res) {
    uint64_t borrow = 0;
    size_t len = bitmap_x_include_null.size();

    // 注意：bitmap_sub是从后往前遍历，所以我们也这样实现
    for (int i = len - 1; i >= 0; i--) {
        // 1. bitmap_x_include_null | bitmap_mask_high
        uint64_t step1 = bitmap_x_include_null[i] | bitmap_mask_high[i];

        // 2. step1 - bitmap_mask_low (带借位)
        uint64_t step2 = bitmap_mask_low[i] - (step1 + borrow);
        if (bitmap_mask_low[i] >= step1 + borrow) {
            borrow = 0;
        } else {
            borrow = 1;
        }

        // 3. step2 | bitmap_x_include_null
        temp_res[i] = step2 | bitmap_x_include_null[i];
    }
}

int main() {
    // 设置随机数生成器
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis(0, UINT64_MAX);

    // 定义向量长度
    const size_t VECTOR_SIZE = 1000000; // 增大测试数据量以获得更准确的性能测量

    std::cout << "=== Bitmap操作性能对比测试 ===" << std::endl;
    std::cout << "向量大小: " << VECTOR_SIZE << std::endl;

    // 生成测试数据
    std::vector<uint64_t> bitmap_x_include_null(VECTOR_SIZE);
    std::vector<uint64_t> bitmap_mask_high(VECTOR_SIZE);
    std::vector<uint64_t> bitmap_mask_low(VECTOR_SIZE);
    std::vector<uint64_t> temp_res1(VECTOR_SIZE);
    std::vector<uint64_t> temp_res2(VECTOR_SIZE);
    std::vector<uint64_t> bitmap_lca1;
    std::vector<uint64_t> bitmap_lca2;
    std::vector<uint64_t> bitmap_lca3;

    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        bitmap_x_include_null[i] = dis(gen);
        bitmap_mask_high[i] = dis(gen);
        bitmap_mask_low[i] = dis(gen);
    }

    // 确保结果向量初始化
    std::fill(temp_res1.begin(), temp_res1.end(), 0);
    std::fill(temp_res2.begin(), temp_res2.end(), 0);

    
    // 方法2: 合并for循环 + bitmap_pext（两个独立的for循环）
    auto start_time_2 = std::chrono::high_resolution_clock::now();

    bitmap_combined_operations(bitmap_x_include_null, bitmap_mask_high, bitmap_mask_low, temp_res2);

    // 2. bitmap_lca = PEXT(temp_res, bitmap_mask_high)
    bitmap_util::bitmap_pext(temp_res2, bitmap_mask_high, bitmap_lca2);

    auto end_time_2 = std::chrono::high_resolution_clock::now();
    auto duration_2 = std::chrono::duration_cast<std::chrono::microseconds>(end_time_2 - start_time_2);

    ////////////////////////////////////////////////////////////////////////////////
    // 方法3: 超级合并（一个for循环搞定所有操作）
    auto start_time_3 = std::chrono::high_resolution_clock::now();

    bitmap_util::bitmap_super_combined(bitmap_x_include_null, bitmap_mask_high, bitmap_mask_low, bitmap_lca3);

    auto end_time_3 = std::chrono::high_resolution_clock::now();
    auto duration_3 = std::chrono::duration_cast<std::chrono::microseconds>(end_time_3 - start_time_3);

    ////////////////////////////////////////////////////////////////////////////////
    //////////////////////////////////////////////////////////////////////////////////

    // 方法1: 分别调用三个函数 + bitmap_pext（四个独立的for循环）
    auto start_time_1 = std::chrono::high_resolution_clock::now();

    // 1. bitmap_x_include_null | bitmap_mask_high
    bitmap_util::bitmap_or(bitmap_x_include_null, bitmap_mask_high, temp_res1);

    // 2. temp_res - bitmap_mask_low
    bitmap_util::bitmap_sub(temp_res1, bitmap_mask_low, temp_res1);

    // 3. temp_res | bitmap_x_include_null
    bitmap_util::bitmap_or(temp_res1, bitmap_x_include_null, temp_res1);

    // 4. bitmap_lca = PEXT(temp_res, bitmap_mask_high)
    bitmap_util::bitmap_pext(temp_res1, bitmap_mask_high, bitmap_lca1);

    auto end_time_1 = std::chrono::high_resolution_clock::now();
    auto duration_1 = std::chrono::duration_cast<std::chrono::microseconds>(end_time_1 - start_time_1);

    ////////////////////////////////////////////////////////////////////////////////
    // 输出性能对比结果
    std::cout << "\n=== 性能对比结果 ===" << std::endl;
    std::cout << "方法1 (四个独立函数调用) 执行时间: " << duration_1.count() << " 微秒" << std::endl;
    std::cout << "方法2 (两个独立函数调用) 执行时间: " << duration_2.count() << " 微秒" << std::endl;
    std::cout << "方法3 (一个超级合并函数) 执行时间: " << duration_3.count() << " 微秒" << std::endl;

    double speedup2 = static_cast<double>(duration_1.count()) / static_cast<double>(duration_2.count());
    double speedup3 = static_cast<double>(duration_1.count()) / static_cast<double>(duration_3.count());

    std::cout << "方法2 比 方法1 快 " << speedup2 << " 倍" << std::endl;
    std::cout << "方法3 比 方法1 快 " << speedup3 << " 倍" << std::endl;

    if (speedup3 >= speedup2) {
        std::cout << "结论: 超级合并函数最快" << std::endl;
    } else {
        std::cout << "结论: 部分合并函数更快" << std::endl;
    }

    // 结果验证
    std::cout << "\n=== 结果验证 ===" << std::endl;
    bool has_error = false;

    // 验证bitmap_lca结果
    std::vector<size_t> sizes = {bitmap_lca1.size(), bitmap_lca2.size(), bitmap_lca3.size()};
    std::vector<std::vector<uint64_t>*> results = {&bitmap_lca1, &bitmap_lca2, &bitmap_lca3};
    const char* method_names[] = {"方法1", "方法2", "方法3"};

    // 检查所有方法的大小是否一致
    size_t expected_size = bitmap_lca1.size();
    for (size_t i = 1; i < 3; ++i) {
        if (sizes[i] != expected_size) {
            std::cout << "bitmap_lca大小不匹配! " << method_names[0] << "大小 = " << expected_size
                      << ", " << method_names[i] << "大小 = " << sizes[i] << std::endl;
            has_error = true;
        }
    }

    // 如果大小都一致，检查内容是否一致
    if (!has_error) {
        for (size_t i = 0; i < expected_size; ++i) {
            for (size_t method = 1; method < 3; ++method) {
                if ((*results[0])[i] != (*results[method])[i]) {
                    std::cout << "bitmap_lca结果不匹配! i = " << i
                              << ", " << method_names[0] << " = " << std::bitset<64>((*results[0])[i])
                              << ", " << method_names[method] << " = " << std::bitset<64>((*results[method])[i]) << std::endl;
                    has_error = true;
                    break; // 只显示第一个错误
                }
            }
            if (has_error) break;
        }
    }

    if (!has_error) {
        std::cout << "结果验证通过: 三个方法产生相同的bitmap_lca结果" << std::endl;
        std::cout << "bitmap_lca大小: " << expected_size << std::endl;
    } else {
        std::cout << "结果验证失败: 方法产生不同的结果" << std::endl;
    }

    return 0;
}
