#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <type_traits>
#include <math.h>

namespace BLEND
{
	// 文档数据库类型定义
	using doc_id_t = uint64_t;           // 文档ID
	using collection_id_t = uint16_t;    // 集合labelID
	using label_t = collection_id_t;     // label/collection ID (alias for clarity)
	using document_t = std::string;      // 文档内容(JSON字符串)
	using shard_id_t = uint32_t;         // 分片ID

	// 主键值类型（复合主键使用|分隔的字符串形式）
	using PrimaryKeyValue = std::string;

	using sstable_offset_t = uint64_t;
	using tree_structure_t = uint16_t;
	using field_type_t = uint16_t;
	using field_value_pos_in_columnar_data_t = uint32_t;
	using doc_offset_t = uint32_t;
	using idx_t = uint32_t;
	using time_t = uint64_t;
	using filter_t = uint64_t;

	// 文档数据库字段类型定义
	enum class FieldType : uint8_t {
		STRING,
		INT64,
		INT32,
		UINT8, // 主要是为了存储树结构非叶子节点的json内pk
		DOUBLE,
		BOOL,
		ARRAY,
		GROUP,
		GROUPARRAY,
		NIL,  // 使用NIL替代NULL，避免与C++关键字冲突
		TIMESTAMP,
		BINARY,
	};

	// 常量定义
	const unsigned long singel_filter_allocation_size = sizeof(size_t) + sizeof(idx_t);
	const idx_t NONEINDEX = UINT32_MAX;
	const doc_id_t MAXDOCID = UINT64_MAX;
	const time_t MAXTIME = UINT64_MAX;

	enum class ValueFilterType {
		EQUAL,
		NOT_EQUAL,
		GREATER_THAN,
		GREATER_THAN_OR_EQUAL,
		LESS_THAN,
		LESS_THAN_OR_EQUAL,
		PREFIX,
		IN,
		NOT_IN,
		PREFIX_IN,
		EVEN,
		MODULO_EQUAL,
	};
	template<typename T>
	struct ValueFilter {
		ValueFilterType filter_type;
		T filter_value;
		std::vector<T> filter_values;
		T divisor{};
		bool is_filter(T value) {
			switch (filter_type) {
				case ValueFilterType::EQUAL:
					return value == filter_value;
				case ValueFilterType::NOT_EQUAL:
					return value != filter_value;
				case ValueFilterType::GREATER_THAN:
					return value > filter_value;
				case ValueFilterType::GREATER_THAN_OR_EQUAL:
					return value >= filter_value;
				case ValueFilterType::LESS_THAN:
					return value < filter_value;
				case ValueFilterType::LESS_THAN_OR_EQUAL:
					return value <= filter_value;
				case ValueFilterType::PREFIX:
					if constexpr (std::is_same_v<T, std::string>) {
						return value.size() >= filter_value.size() &&
							value.compare(0, filter_value.size(), filter_value) == 0;
					}
					return false;
				case ValueFilterType::IN:
					return std::find(filter_values.begin(), filter_values.end(), value) != filter_values.end();
				case ValueFilterType::NOT_IN:
					return std::find(filter_values.begin(), filter_values.end(), value) == filter_values.end();
				case ValueFilterType::PREFIX_IN:
					if constexpr (std::is_same_v<T, std::string>) {
						for (const auto& prefix : filter_values)
							if (value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0)
								return true;
					}
					return false;
				case ValueFilterType::EVEN:
					if constexpr (std::is_integral_v<T>) {
						return (value % 2) == 0;
					}
					return false;
				case ValueFilterType::MODULO_EQUAL:
					if constexpr (std::is_integral_v<T>) {
						return divisor > 0 && value % divisor == filter_value;
					}
					return false;
				default:
					return false; // 未知过滤类型，返回false
			}
		}
	};	


	// 文档数据库比较器类型
	struct DocumentIdComparator {
		bool operator()(const std::pair<doc_id_t, idx_t>& a,
			const std::pair<doc_id_t, idx_t>& b) const {
			return a.first < b.first;
		}
	};

	struct FieldValueComparator {
		bool operator()(const std::pair<std::string, std::string>& a,
			const std::pair<std::string, std::string>& b) const {
			return a.first < b.first;
		}
	};
}
