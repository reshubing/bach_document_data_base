#pragma once

#include <bit>
#include <math.h>
#include <memory>
#include <string>
#include <algorithm>
#include <type_traits>
#include <vector>
#include "Options.h"
#include "types.h"
#include <immintrin.h>
#include <stdint.h>
#include <stdlib.h>
namespace BACH
{
		namespace util
		{
			inline void PutFixed(std::string& dst, const std::string& val)
			{
				dst.append(val);
			}

			template<typename T>
			inline void PutFixed(std::string& dst, T val)
			{
				static_assert(std::is_trivially_copyable_v<T>, "PutFixed only supports trivially copyable types");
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

				// 块内原生PEXT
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

					// 提取当前src块的低位数据
					if (src_block_idx < src_blocks) {
						tmp_dep = src[src_block_idx] >> local_offset;
					}

					// 提取下一个src块的高位数据并拼接
					if (src_block_idx > 0) {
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

		inline uint32_t bitmap_get_mh_from_ml(
			std::vector<uint64_t>& ml,
			std::vector<uint64_t>& mh,
			size_t logical_count) 
		{
			uint32_t len = ml.size();
			mh.clear();
			mh.resize(len, 0);
			if (len == 0 || logical_count == 0) {
				return len;
			}
			size_t head_bits = logical_count % 64;
			if (head_bits == 0) {
				head_bits = 64;
			}
			mh[0] = (1ULL << (head_bits - 1)) | (ml[0] >> 1);
			for (size_t i = 1; i < len; ++i) {
				mh[i] = ((ml[i - 1] & 1ULL) << 63) | (ml[i] >> 1);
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
		static inline void bitmap_sub(std::vector<uint64_t>& src, std::vector<uint64_t>& dst, std::vector<uint64_t>& res) {
			uint64_t borrow = 0;
			size_t len = src.size();
			for (int i = len - 1; i >= 0; i--) {
				res[i] = dst[i] - (src[i] + borrow);
				if(dst[i] >= src[i] + borrow) {
					borrow = 0;
				}
				else {
					borrow = 1;
				}
				//  std::cout<<std::bitset<64>(res[i]) << "res - ml\n";
			}
		}

		inline std::pair<size_t, uint64_t> bitmap_slot_by_rank(
			size_t rank,
			size_t logical_count,
			size_t block_count)
		{
			size_t padded_width = block_count * 64;
			size_t global_index = padded_width - logical_count + rank;
			size_t block_index = global_index / 64;
			size_t bit_index_from_left = global_index % 64;
			return {block_index, 1ULL << (63 - bit_index_from_left)};
		}

		inline bool bitmap_test_by_rank(
			const std::vector<uint64_t>& bitmap,
			size_t logical_count,
			size_t rank)
		{
			if (rank >= logical_count || bitmap.empty()) {
				return false;
			}
			auto [block_index, bit_mask] = bitmap_slot_by_rank(rank, logical_count, bitmap.size());
			return block_index < bitmap.size() && (bitmap[block_index] & bit_mask) != 0;
		}

		inline void bitmap_set_by_rank(
			std::vector<uint64_t>& bitmap,
			size_t logical_count,
			size_t rank)
		{
			if (rank >= logical_count || bitmap.empty()) {
				return;
			}
			auto [block_index, bit_mask] = bitmap_slot_by_rank(rank, logical_count, bitmap.size());
			if (block_index < bitmap.size()) {
				bitmap[block_index] |= bit_mask;
			}
		}

		inline void bitmap_clear_by_rank(
			std::vector<uint64_t>& bitmap,
			size_t logical_count,
			size_t rank)
		{
			if (rank >= logical_count || bitmap.empty()) {
				return;
			}
			auto [block_index, bit_mask] = bitmap_slot_by_rank(rank, logical_count, bitmap.size());
			if (block_index < bitmap.size()) {
				bitmap[block_index] &= ~bit_mask;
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
			std::shared_ptr<BACH::Options> options, idx_t level)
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
