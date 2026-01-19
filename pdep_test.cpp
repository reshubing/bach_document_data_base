#include <iostream>
#include <chrono>
#include <vector>
#include <random>
#include <immintrin.h> // for BMI2 intrinsics
#include "include/dynamic_bitset/include/sul/dynamic_bitset.hpp"

// 软件模拟bitmap PDEP操作，使用sul::dynamic_bitset
// PDEP: 将src中的位按照mask指定的位置"沉积"到结果中
sul::dynamic_bitset<>* bitmap_pdep_soft(const sul::dynamic_bitset<>& src,
                                       const sul::dynamic_bitset<>& mask) {
    auto* result = new sul::dynamic_bitset<>();
    size_t mask_size = mask.size();

    // 预分配足够的空间
    result->resize(mask_size);

    // 遍历mask的所有位，按照mask为1的位置从src中取位放置
    size_t src_bit_pos = 0;
    for (size_t i = 0; i < mask_size; i++) {
        if (mask[i]) {
            // mask中第i位为1，从src中取对应位
            if (src_bit_pos < src.size() && src[src_bit_pos]) {
                result->set(i);
            }
            src_bit_pos++;
        }
        // mask中为0的位，结果位保持0
    }

    return result;
}

// 硬件加速版本（基于utils.h中的bitmap_pdep实现）
uint32_t bitmap_pdep_hardware(const uint64_t* src, uint32_t src_blocks,
                             const uint64_t* mask, uint32_t mask_blocks,
                             std::vector<uint64_t>& dst) {
    // 初始化dst：清空原有数据，预留mask_blocks大小并初始化为0（与mask长度匹配）
    dst.clear();
    dst.resize(mask_blocks, 0);

    uint64_t global_offset = 0; // 全局位偏移：记录已从src中沉积的总位数
    // 遍历所有掩码块（PDEP仅需遍历mask_blocks，dst与mask块数一一对应）
    for (uint32_t i = 0; i < mask_blocks; i++) {
        uint64_t mask_block = mask[i];
        if (mask_block == 0) {
            continue; // 掩码块为0，无沉积位置，dst[i]保持0即可
        }

        // 统计当前掩码块的置1位数量（当前块需要沉积的位数）
        uint32_t bit_count = _mm_popcnt_u64(mask_block);

        // 计算从src中提取数据的块索引和块内偏移
        uint32_t src_block_idx = static_cast<uint32_t>(global_offset / 64); // src的当前块索引
        uint32_t local_offset = static_cast<uint32_t>(global_offset % 64);  // src当前块内的位偏移

        // 从src中提取待沉积的位数据tmp_dep（处理跨src块的情况）
        uint64_t tmp_dep = 0;
        if (local_offset + bit_count <= 64) {
            // 情况1：不跨src块，直接从当前src块提取对应位
            if (src_block_idx < src_blocks) {
                // 右移local_offset位，提取低bit_count位有效数据
                tmp_dep = (src[src_block_idx] >> local_offset) & ((1ULL << bit_count) - 1);
            }
            // 若src_block_idx >= src_blocks，tmp_dep保持0（无可用位沉积）
        } else {
            // 情况2：跨src块，拼接当前src块和下一个src块的位数据
            uint32_t low_bit_count = 64 - local_offset; // 当前src块可提取的位数
            uint32_t high_bit_count = bit_count - low_bit_count; // 下一个src块需要提取的位数

            // 提取当前src块的高位数据
            if (src_block_idx < src_blocks) {
                tmp_dep = src[src_block_idx] >> local_offset;
            }

            // 提取下一个src块的低位数据并拼接
            if (src_block_idx + 1 < src_blocks) {
                tmp_dep |= (src[src_block_idx + 1] & ((1ULL << high_bit_count) - 1)) << low_bit_count;
            }
        }

        // 块内原生PDEP操作：将tmp_dep沉积到当前mask_block对应位置
        dst[i] = _pdep_u64(tmp_dep, mask_block);

        // 更新全局偏移：累计已沉积的总位数
        global_offset += bit_count;
    }

    // 返回dst的有效块数（与mask_blocks一致，保持与PEXT接口统一）
    return dst.size();
}

int main() {
    // 测试参数
    const size_t MASK_SIZE = 10000000; // mask bitmap大小（位数）
    const size_t SRC_SIZE = 4000000;   // src数据大小（位数），通常小于mask
    const int TEST_COUNT = 100;        // 测试次数

    // 生成测试数据
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<size_t> mask_dis(0, MASK_SIZE - 1);
    std::uniform_int_distribution<size_t> src_dis(0, SRC_SIZE - 1);

    // 创建随机bitmap
    sul::dynamic_bitset<>* src_bitmap = new sul::dynamic_bitset<>(SRC_SIZE);
    sul::dynamic_bitset<>* mask_bitmap = new sul::dynamic_bitset<>(MASK_SIZE);

    // 随机设置一些位为1
    for (int i = 0; i < SRC_SIZE; i++) {  // 设置10%的src位为1
        size_t pos = src_dis(gen);
        src_bitmap->set(pos);
    }

    for (int i = 0; i < MASK_SIZE * 4; i++) {  // 设置5%的mask位为1
        size_t pos = mask_dis(gen);
        mask_bitmap->set(pos);
    }

    sul::dynamic_bitset<>* result_soft = nullptr;

    // 转换为uint64_t数组供硬件版本使用
    size_t src_blocks = (SRC_SIZE + 63) / 64;
    size_t mask_blocks = (MASK_SIZE + 63) / 64;
    std::vector<uint64_t> src_array(src_blocks, 0);
    std::vector<uint64_t> mask_array(mask_blocks, 0);

    for (size_t i = 0; i < SRC_SIZE; i++) {
        if (src_bitmap->test(i)) {
            src_array[i / 64] |= (1ULL << (i % 64));
        }
    }
    for (size_t i = 0; i < MASK_SIZE; i++) {
        if (mask_bitmap->test(i)) {
            mask_array[i / 64] |= (1ULL << (i % 64));
        }
    }

    // 为硬件版本结果分配空间
    std::vector<uint64_t> dst_hardware;
    uint32_t result_blocks_hardware = 0;

    // 测试软件版本性能
    auto start_soft = std::chrono::high_resolution_clock::now();
    for (int test = 0; test < TEST_COUNT; ++test) {
        delete result_soft;  // 清理上一次的结果
        result_soft = bitmap_pdep_soft(*src_bitmap, *mask_bitmap);
    }
    auto end_soft = std::chrono::high_resolution_clock::now();

    // 测试硬件版本性能
    auto start_hardware = std::chrono::high_resolution_clock::now();
    for (int test = 0; test < TEST_COUNT; ++test) {
        dst_hardware.clear();
        result_blocks_hardware = bitmap_pdep_hardware(src_array.data(), src_blocks,
                                                     mask_array.data(), mask_blocks,
                                                     dst_hardware);
    }
    auto end_hardware = std::chrono::high_resolution_clock::now();

    // 计算性能
    auto duration_soft = std::chrono::duration_cast<std::chrono::milliseconds>(end_soft - start_soft);
    auto duration_hardware = std::chrono::duration_cast<std::chrono::milliseconds>(end_hardware - start_hardware);

    // 计算处理的数据量
    uint64_t total_bits_processed = (uint64_t)TEST_COUNT * MASK_SIZE;

    std::cout << "Dynamic Bitset PDEP性能测试结果:" << std::endl;
    std::cout << "==================================" << std::endl;
    std::cout << "测试配置:" << std::endl;
    std::cout << "  - mask bitmap大小: " << MASK_SIZE << " 位" << std::endl;
    std::cout << "  - src数据大小: " << SRC_SIZE << " 位" << std::endl;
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
