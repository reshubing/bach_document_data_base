#pragma once

#include <bit>
#include <math.h>
#include <memory>
#include <string>
#include <algorithm>
#include <vector>
#include "Options.h"
#include "types.h"
#include <immintrin.h>
#include <stdint.h>
#include <stdlib.h>
namespace BLEND
{
	namespace util
	{
		template<typename T>
		inline void PutFixed(std::string& dst, T val)
		{
			uint32_t n = sizeof(val);
			dst.append((char*)(&val), n);
		}
		template<typename T>
		inline std::string PutFixed(T val)
		{
			std::string result;
			PutFixed(result, val);
			return result;
		}
		template<typename T>
		inline void DecodeFixed(const char* data, T& val)
		{
			val = *(reinterpret_cast<const T*>(data));
		}

		inline uint32_t murmur_hash2(const void* key, uint32_t len) {
			// 'm' and 'r' are mixing constants generated offline.
			// They're not really 'magic', they just happen to work well.
			static constexpr uint32_t seed = 0xbc451d34;
			static constexpr uint32_t m = 0x5bd1e995;
			static constexpr uint32_t r = 24;

			// Initialize the hash to a 'random' value

			uint32_t h = seed ^ len;

			// Mix 4 bytes at a time into the hash

			const uint8_t* data = (const unsigned char*)key;

			while (len >= 4) {
				uint32_t k = *(uint32_t*)data;

				k *= m;
				k ^= k >> r;
				k *= m;

				h *= m;
				h ^= k;

				data += 4;
				len -= 4;
			}

			// Handle the last few bytes of the input array

			switch (len) {
			case 3:
				h ^= data[2] << 16;
			case 2:
				h ^= data[1] << 8;
			case 1:
				h ^= data[0];
				h *= m;
			};

			// Do a few final mixes of the hash to ensure the last few
			// bytes are well-incorporated.

			h ^= h >> 13;
			h *= m;
			h ^= h >> 15;

			return h;
		}

		// 动态长度Bitmap的PEXT操作 
		// src: 源位图（紧凑存储待沉积的位数据），uint64_t数组
		// mask: 掩码位图（指定沉积位置），uint64_t数组
		// dst: 输出位图（沉积后的结果，与mask长度匹配），std::vector<uint64_t>引用
		// 返回值：dst的有效块数（即mask_blocks，保持与PEXT接口一致性）
		// dst的内容会被清空并重新填充，所以dst指针不能和src以及mask一样
		inline uint32_t bitmap_pext(std::vector<uint64_t>& src,
			std::vector<uint64_t>& mask,
			std::vector<uint64_t>& dst) {
			dst.clear();
			uint64_t dst_buf = 0, global_offset = 0;
			uint32_t src_blocks = src.size(), mask_blocks = mask.size();
			uint32_t max_blocks = std::max(src_blocks, mask_blocks);
			for (int i = max_blocks - 1; i >= 0; --i) {
				uint64_t src_block = i < (int)src_blocks ? src[i] : 0;
				uint64_t mask_block = i < (int)mask_blocks ? mask[i] : 0;
				if (!mask_block) continue;
				uint64_t tmp_ext = _pext_u64(src_block, mask_block);
				uint32_t bit_count = _mm_popcnt_u64(mask_block);
				uint32_t local_offset = global_offset % 64;
				if (local_offset + bit_count <= 64) dst_buf |= tmp_ext << local_offset;
				else { uint32_t low_bits = 64 - local_offset; dst_buf |= tmp_ext << local_offset; dst.push_back(dst_buf); dst_buf = tmp_ext >> low_bits; }
				global_offset += bit_count;
				if (global_offset % 64 == 0) { dst.push_back(dst_buf); dst_buf = 0; }
			}
			if (global_offset % 64 != 0) dst.push_back(dst_buf);
			std::reverse(dst.begin(), dst.end());
			return dst.size();
		}

		// 动态长度Bitmap的PDEP操作 
		// src: 源位图（紧凑存储待沉积的位数据），uint64_t数组
		// mask: 掩码位图（指定沉积位置），uint64_t数组
		// dst: 输出位图（沉积后的结果，与mask长度匹配），std::vector<uint64_t>引用
		// 返回值：dst的有效块数（即mask_blocks，保持与PEXT接口一致性）
		// dst可以和mask是同一个指针，但是不能和src是同一个指针
		inline uint32_t bitmap_pdep(std::vector<uint64_t>& src,
			std::vector<uint64_t>& mask, 
			std::vector<uint64_t>& dst) {
			uint32_t src_blocks = src.size();
			uint32_t mask_blocks = mask.size();

			uint64_t global_offset = 0; // 全局位偏移：记录已从src中沉积的总位数
			// 遍历所有掩码块（PDEP仅需遍历mask_blocks，dst与mask块数一一对应）
			for (int i = mask_blocks - 1; i >= 0; i--) {
				uint64_t mask_block = mask[i];
				if (mask_block == 0) {
					dst[i] = 0;
					continue; // 掩码块为0，无沉积位置，dst[i]保持0即可
				}

				// 统计当前掩码块的置1位数量（当前块需要沉积的位数）
				uint64_t bit_count = _mm_popcnt_u64(mask_block);

				if(src_blocks < global_offset / 64 + 1) {
					dst[i] = 0;
					continue;
				}
				// 计算从src中提取数据的块索引和块内偏移
				uint64_t src_block_idx = src_blocks - global_offset / 64 - 1; // src的当前块索引
				uint64_t local_offset = global_offset % 64;  // src当前块内的位偏移

				// 从src中提取待沉积的位数据tmp_dep（处理跨src块的情况）
				uint64_t tmp_dep = 0;
				if (local_offset + bit_count <= 64) {
					// 情况1：不跨src块，直接从当前src块提取对应位
					// 右移local_offset位，提取低bit_count位有效数据
					tmp_dep = src[src_block_idx] >> local_offset;
				} else {
					// 情况2：跨src块，拼接当前src块和下一个src块的位数据
					uint64_t low_bit_count = 64 - local_offset; // 当前src块可提取的位数
					// uint64_t high_bit_count = bit_count - low_bit_count; // 下一个src块需要提取的位数

					// 提取当前src块的低位数据
					if (src_block_idx < src_blocks) {
						tmp_dep = src[src_block_idx] >> local_offset;
					}

					// 提取下一个src块的高位数据并拼接。
					// 注意：src_block_idx 是 uint64_t，写成 `src_block_idx - 1 >= 0`
					// 永远为真，当 src_block_idx==0 时 `src_block_idx - 1` 会无符号回绕成
					// UINT64_MAX，src[UINT64_MAX] 的地址落在 buffer 前 8 字节 → 堆越界读。
					// src_block_idx==0 表示已无更低索引的源块，高位应视为 0，直接跳过。
					if (src_block_idx >= 1) {
						tmp_dep |= src[src_block_idx - 1] << low_bit_count;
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

		// ml -> mh：mh 是 ml 的全宽右移 1 位（MSB 优先，向更高全局索引方向），并在顶层段
		// (seg0) 的 header 位补一个 sentinel。
		// valid_bits = 该掩码的有效位数(= field_type_include_null_count)，用于定位右对齐时
		// block0 的填充量 zero_off。sentinel 必须落在最高有效位之上一位 bit(64-zero_off)（填充区），
		// 否则（放在 bit63）当 zero_off>0 时会误提取一个填充位，导致顶层段(第一个 doc)恒被误选。
		inline uint32_t bitmap_get_mh_from_ml(
			std::vector<uint64_t>& ml,
			std::vector<uint64_t>& mh,
			size_t valid_bits)
		{
			uint32_t len = ml.size();
			mh.clear();
			mh.resize(len, 0);
			size_t zero_off = (64 - (valid_bits % 64)) % 64; // 右对齐时 block0 的前导 0 填充量
			mh[0] = ml[0] >> 1;
			if (zero_off > 0) {
				mh[0] |= (1ULL << (64 - zero_off)); // sentinel：最高有效位之上一位
			} else {
				// valid_bits 为 64 整数倍时无填充位可放 sentinel（本数据集不出现该边界）。
				mh[0] |= (1ULL << 63);
			}
			for (size_t i = 1; i < len; ++i) {
				mh[i] = (ml[i-1] << 63) | (ml[i] >> 1);
			}
			return len;
		}

		// res 可以和src或者dst是同一个指针,src和dst等长
		static inline void bitmap_or(std::vector<uint64_t>& src, std::vector<uint64_t>& dst, std::vector<uint64_t>& res) {
			for (size_t i = 0; i < dst.size(); ++i) {
				res[i] = src[i] | dst[i];
			}
		}

		// res 可以和src或者dst是同一个指针,src和dst等长
		// 计算 res = dst - src（多字大整数减法，block0 为最高有效字，block[len-1] 为最低有效字）。
		// 关键：res 可能与 src 或 dst 别名，故必须在写入 res[i] 之前把 src[i]/dst[i] 读入局部变量，
		// 否则借位判断会读到已被覆盖的值（历史 bug）。同时正确处理 src[i]+borrow 的溢出：
		// 当 borrow==1 且 src[i]==UINT64_MAX 时，真实减数为 2^64 > dst[i]，必然产生借位。
		static inline void bitmap_sub(std::vector<uint64_t>& src, std::vector<uint64_t>& dst, std::vector<uint64_t>& res) {
			uint64_t borrow = 0;
			size_t len = src.size();
			for (int i = (int)len - 1; i >= 0; i--) {
				uint64_t s = src[i];
				uint64_t d = dst[i];
				uint64_t subtrahend = s + borrow;          // 可能溢出到 0（当 s==MAX 且 borrow==1）
				uint64_t new_borrow;
				if (borrow && s == ~uint64_t(0)) {
					// s + borrow 溢出：真实减数为 2^64 > d，必借位；d - 2^64 (mod 2^64) == d
					new_borrow = 1;
				} else {
					new_borrow = (d < subtrahend) ? 1 : 0;
				}
				res[i] = d - subtrahend;
				borrow = new_borrow;
			}
		}		

		inline std::string BuildSSTPath(std::string_view label,
			uint32_t level, doc_id_t doc_id_b, idx_t id)
		{
			return static_cast<std::string>(label) + "_"
				+ std::to_string(level) + "_"
				+ std::to_string(doc_id_b) + "_"
				+ std::to_string(id) + ".sst";
		}
		inline idx_t GetFileIdBySSTPath(std::string sst_path)
		{
			idx_t file_id = 0;
			idx_t x = 1;
			for (auto i = sst_path.size(); i > 0; i++)
			{
				if (sst_path[i] == '_')
					break;
				file_id = file_id + x * (sst_path[i] - '0');
				x *= 10;
			}
			return file_id;
		}
		template<typename A, typename B>
		inline A fast_pow(A a, B b)
		{
			A ans = 1;
			for (; b; b >>= 1, a = a * a)
				if (b & 1)
					ans *= a;
			return ans;
		}
		inline size_t ClacFileSize(
			std::shared_ptr<BLEND::Options> options, idx_t level)
		{
			return options->MEMORY_MERGE_NUM * fast_pow(
				options->FILE_MERGE_NUM, level);
		}
		inline size_t highbit(size_t x)
		{
			if (x == 0) return 0;
			return 31 - __builtin_clz(x);
		}
		template<typename T>
		inline T GetDecodeFixed(const char* data)
		{
			return *(reinterpret_cast<const T*>(data));
		}
	}
}
