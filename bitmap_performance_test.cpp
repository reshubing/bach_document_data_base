#include <iostream>
#include <vector>
#include <random>
#include <chrono>
#include <cstdint>

inline uint32_t bitmap_pext(std::vector<uint64_t>& src,
    std::vector<uint64_t>& mask,
    std::vector<uint64_t>& dst) {

    dst.clear();
    uint64_t dst_buf = 0;
    uint64_t global_offset = 0;
    uint32_t src_blocks = src.size();
    uint32_t mask_blocks = mask.size();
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
    // 设置随机数生成器
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis(0, UINT64_MAX);

    // 定义向量长度
    const size_t VECTOR_SIZE = 10000; // 可以根据需要调整

    // 生成随机数据
    std::vector<uint64_t> fb(VECTOR_SIZE);
    std::vector<uint64_t> ml(VECTOR_SIZE);
    

    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        fb[i] = dis(gen);
        ml[i] = dis(gen);
    }
    ml[ml.size() - 1] |= 1;

    ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

    // 开始计时 Part1
    auto start_time_1 = std::chrono::high_resolution_clock::now();

    std::vector<uint64_t> mh(VECTOR_SIZE);
    mh[0] = (1 << 63) | (ml[0] >> 1);
    for (size_t i = 1; i < VECTOR_SIZE; ++i) {
        mh[i] = (ml[i-1] << 63) | (ml[i] >> 1);
    }

    // 结果向量
    std::vector<uint64_t> res(VECTOR_SIZE);

    // res = fb | mh
    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        res[i] = fb[i] | mh[i];
    }

    // res = res - ml
    uint64_t borrow = 0;
    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        if(res[i] >= mh[i] + borrow) {
            res[i] -= mh[i] + borrow; 
            borrow = 0;
        }
        else {
            res[i] -= mh[i] + borrow; 
            borrow = 1; 
        }
    }
    
    // res = res | fb
    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        res[i] |= fb[i];
    }

    // res = PEXT(res,fb)
    std::vector<uint64_t> ans1;
    bitmap_pext(res, fb, ans1);

    // 结束计时
    auto end_time_1 = std::chrono::high_resolution_clock::now();
    auto duration_1 = std::chrono::duration_cast<std::chrono::microseconds>(end_time_1 - start_time_1); 

    ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

    // 开始计时 Part2
    auto start_time_2 = std::chrono::high_resolution_clock::now();

    std::vector<uint64_t> ans2;
    bool all_zero = true;
    size_t num = 0;
    uint64_t ans = 0;
    for (size_t i = 0; i < VECTOR_SIZE; ++i) {
        for(size_t j = 0; j < 64; ++j) {
            if(fb[i] & 1) {
                all_zero = false;
            }
            if(ml[i] & 1) {
                num ++;
                if (all_zero) {
                    ans <<= 1;
                    ans |= 1;
                    all_zero = false;
                }
                if(num == 64) {
                    ans2.push_back(ans);
                    ans = 0;
                }
            }
            fb[i] >>= 1;
            ml[i] >>= 1;
        } 
    }
    if(num != 0){
        ans2.push_back(ans << (64 - num));
    }

    // 结束计时
    auto end_time_2 = std::chrono::high_resolution_clock::now();
    auto duration_2 = std::chrono::duration_cast<std::chrono::microseconds>(end_time_2 - start_time_2); 

    ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

    // 输出性能对比结果
    std::cout << "=== 性能对比结果 ===" << std::endl;
    std::cout << "向量大小: " << VECTOR_SIZE << std::endl;
    std::cout << "Part1 (PEXT指令) 执行时间: " << duration_1.count() << " 微秒" << std::endl;
    std::cout << "Part2 (位循环) 执行时间: " << duration_2.count() << " 微秒" << std::endl;

    double speedup = static_cast<double>(duration_2.count()) / static_cast<double>(duration_1.count());
    std::cout << "Part1 比 Part2 快 " << speedup << " 倍" << std::endl;

    if (speedup > 1.0) {
        std::cout << "结论: PEXT指令实现更快" << std::endl;
    } else {
        std::cout << "结论: 位循环实现更快" << std::endl;
    }

    // 结果验证
    std::cout << "\n=== 结果验证 ===" << std::endl;
    bool has_error = false;
    for (size_t i = 0; i < ans1.size(); ++i) {
        if (i >= ans2.size() || ans1[i] != ans2[i]) {
            std::cout << "结果不匹配! i = " << i << ", ans1 = " << ans1[i] << ", ans2 = " << (i < ans2.size() ? ans2[i] : 0) << std::endl;
            has_error = true;
        }
    }

    if (!has_error) {
        std::cout << "结果验证通过: 两个实现产生相同的结果" << std::endl;
    }

    return 0;
}
