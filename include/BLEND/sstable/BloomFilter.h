#pragma once

#include <cmath>
#include <vector>
#include "BLEND/utils/types.h"
#include "BLEND/utils/utils.h"

namespace BLEND
{
	class BloomFilter
	{
	public:
		BloomFilter() = default;
		~BloomFilter() = default;
		BloomFilter(idx_t keys_num, double false_positive);
		std::string& data();
		void insert(const doc_id_t& dst);
		void create_from_data(int32_t func_num, std::string& bits);
		bool exists(const doc_id_t& dst);
		int32_t get_func_num()const { return hash_func_num; }
	private:
		int32_t bits_per_key = 0;
		int32_t hash_func_num = 0;
		std::string bits_array;
	};
}