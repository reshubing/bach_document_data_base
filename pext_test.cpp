#include <iostream>
#include <chrono>
#include <vector>
#include <random>
#include <immintrin.h> // for BMI2 intrinsics
#include "include/dynamic_bitset/include/sul/dynamic_bitset.hpp"

// 软件模拟bitmap PEXT操作，使用sul::dynamic_bitset
sul::dynamic_bitset<>* bitmap_pext_soft(const sul::dynamic_bitset<>& src,
                                       const sul::dynamic_bitset<>& mask) {
    auto* result = new sul::dynamic_bitset<>();
    size_t min_size = std::min(src.size(), mask.size());

    // 预分配足够的空间
    result->resize(min_size);

    // 同时遍历src和mask，把mask中为1的对应src的位放到result中
    size_t result_bit_pos = 0;
    for (size_t i = 0; i < min_size; i++) {
        if (mask[i]) {
            if (src[i]) {
                result->set(result_bit_pos);
            }
            result_bit_pos++;
        }
    }
    result_bit_pos = (result_bit_pos + 63) / 64 * 64;
    // 调整结果大小到实际使用的位数
    result->resize(result_bit_pos);
    return result;
}

// 硬件加速版本（使用_mm_pext_u64）
uint32_t bitmap_pext_hardware(const uint64_t* src, uint32_t src_blocks,
                             const uint64_t* mask, uint32_t mask_blocks,
                             std::vector<uint64_t>& dst) {
    uint64_t dst_buf = 0;
    uint64_t global_offset = 0;
    uint32_t max_blocks = (src_blocks > mask_blocks) ? src_blocks : mask_blocks;

    for (uint32_t i = 0; i < max_blocks; i++) {
        // 获取当前块的src和mask数据（超出长度则为0）
        uint64_t src_block = (i < src_blocks) ? src[i] : 0;
        uint64_t mask_block = (i < mask_blocks) ? mask[i] : 0;
        if (mask_block == 0) continue; // 掩码块为0，无提取位

        // 块内原生PEXT
        uint64_t tmp_ext = _pext_u64(src_block, mask_block);
        // 统计掩码块置1位数量
        uint32_t bit_count = _mm_popcnt_u64(mask_block);
        // 计算本地偏移
        uint32_t local_offset = global_offset % 64;

        // 拼接结果到dst
        if (local_offset + bit_count <= 64) {
            // 不跨dst块
            dst_buf |= tmp_ext << local_offset;
        } else {
            // 跨dst块，先存当前块，再处理高位
            uint32_t low_bits = 64 - local_offset;
            dst_buf |= tmp_ext << local_offset;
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

    return dst.size();
}

int main() {
    // 测试参数
    const size_t BITMAP_SIZE = 10000000; // bitmap大小（位数）
    const int TEST_COUNT = 100;        // 测试次数

    // 生成测试数据
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<size_t> size_dis(0, BITMAP_SIZE - 1);

    // 创建随机bitmap
    sul::dynamic_bitset<>* src_bitmap = new sul::dynamic_bitset<>(BITMAP_SIZE);
    sul::dynamic_bitset<>* mask_bitmap = new sul::dynamic_bitset<>(BITMAP_SIZE);

    // 随机设置一些位为1
    for (int i = 0; i < BITMAP_SIZE * 4; i++) {  // 设置5%的位为1
        size_t pos = size_dis(gen);
        src_bitmap->set(pos);

        pos = size_dis(gen);
        mask_bitmap->set(pos);
    }

    sul::dynamic_bitset<>* result_soft = nullptr;

    // 转换为uint64_t数组供硬件版本使用
    size_t src_blocks = (BITMAP_SIZE + 63) / 64;
    size_t mask_blocks = (BITMAP_SIZE + 63) / 64;
    std::vector<uint64_t> src_array(src_blocks, 0);
    std::vector<uint64_t> mask_array(mask_blocks, 0);

    for (size_t i = 0; i < BITMAP_SIZE; i++) {
        if (src_bitmap->test(i)) {
            src_array[i / 64] |= (1ULL << (i % 64));
        }
        if (mask_bitmap->test(i)) {
            mask_array[i / 64] |= (1ULL << (i % 64));
        }
    }

    // 为硬件版本结果分配足够的空间
    size_t max_dst_blocks = (src_blocks + mask_blocks) * 64 / 64 + 1;
    std::vector<uint64_t> dst_hardware;
    uint32_t result_blocks_hardware = 0;

    // 测试软件版本性能
    auto start_soft = std::chrono::high_resolution_clock::now();
    for (int test = 0; test < TEST_COUNT; ++test) {
        delete result_soft;  // 清理上一次的结果
        result_soft = bitmap_pext_soft(*src_bitmap, *mask_bitmap);
    }
    auto end_soft = std::chrono::high_resolution_clock::now();

    // 测试硬件版本性能
    auto start_hardware = std::chrono::high_resolution_clock::now();
    for (int test = 0; test < TEST_COUNT; ++test) {
        dst_hardware.clear();
        result_blocks_hardware = bitmap_pext_hardware(src_array.data(), src_blocks,
                                                    mask_array.data(), mask_blocks,
                                                    dst_hardware);
    }
    auto end_hardware = std::chrono::high_resolution_clock::now();

    // 计算性能
    auto duration_soft = std::chrono::duration_cast<std::chrono::milliseconds>(end_soft - start_soft);
    auto duration_hardware = std::chrono::duration_cast<std::chrono::milliseconds>(end_hardware - start_hardware);

    // 计算处理的数据量
    uint64_t total_bits_processed = (uint64_t)TEST_COUNT * BITMAP_SIZE;

    std::cout << "Dynamic Bitset PEXT性能测试结果:" << std::endl;
    std::cout << "==================================" << std::endl;
    std::cout << "测试配置:" << std::endl;
    std::cout << "  - bitmap大小: " << BITMAP_SIZE << " 位" << std::endl;
    std::cout << "  - 测试次数: " << TEST_COUNT << std::endl;
    std::cout << "  - 处理的总位数: " << total_bits_processed / 1000000 << "M 位" << std::endl;
    std::cout << std::endl;

    std::cout << "性能结果:" << std::endl;
    std::cout << "  - 软件版本总时间: " << duration_soft.count() << " ms" << std::endl;
    std::cout << "  - 硬件版本总时间: " << duration_hardware.count() << " ms" << std::endl;
    std::cout << "  - 性能比值 (软件/硬件): "
              << static_cast<double>(duration_soft.count()) / duration_hardware.count()
              << "x" << std::endl;
    std::cout << std::endl;

    std::cout << "吞吐量:" << std::endl;
    double soft_throughput = total_bits_processed / (duration_soft.count() / 1000.0) / 1000000.0;
    double hardware_throughput = total_bits_processed / (duration_hardware.count() / 1000.0) / 1000000.0;
    std::cout << "  - 软件版本: " << soft_throughput << " M位/秒" << std::endl;
    std::cout << "  - 硬件版本: " << hardware_throughput << " M位/秒" << std::endl;
    std::cout << std::endl;

    std::cout << "结果信息:" << std::endl;
    std::cout << "  - src bitmap设置的位数: " << src_bitmap->count() << std::endl;
    std::cout << "  - mask bitmap设置的位数: " << mask_bitmap->count() << std::endl;
    if (result_soft) {
        std::cout << "  - 软件版本结果位数: " << result_soft->size() << std::endl;
    }
    std::cout << "  - 硬件版本结果块数: " << result_blocks_hardware << std::endl;
    std::cout << std::endl;

    // 验证两个版本的结果是否一致
    std::cout << "结果一致性验证:" << std::endl;
    bool results_match = true;
    if (result_soft) {
        size_t soft_size = result_soft->size();
        size_t hardware_bits = result_blocks_hardware * 64;

        // 比较位级一致性
        for (size_t i = 0; i < soft_size && i < hardware_bits; i++) {
            bool soft_bit = result_soft->test(i);
            bool hardware_bit = (dst_hardware[i / 64] & (1ULL << (i % 64))) != 0;

            if (soft_bit != hardware_bit) {
                results_match = false;
                std::cout << "  - 第" << i << "位不一致: 软件=" << soft_bit << ", 硬件=" << hardware_bit << std::endl;
                break;
            }
        }

        // 检查长度是否一致
        if (soft_size != hardware_bits) {
            results_match = false;
            std::cout << "  - 结果长度不一致: 软件=" << soft_size << "位, 硬件=" << hardware_bits << "位" << std::endl;
        }

        if (results_match) {
            std::cout << "  - ✓ 软件版本和硬件版本结果完全一致" << std::endl;
        } else {
            std::cout << "  - ✗ 软件版本和硬件版本结果不一致" << std::endl;
        }
    } else {
        std::cout << "  - ✗ 软件版本结果为空，无法进行比较" << std::endl;
    }

    // 清理内存
    delete src_bitmap;
    delete mask_bitmap;
    delete result_soft;

    return 0;
}
