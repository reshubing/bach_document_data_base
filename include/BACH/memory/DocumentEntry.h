#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "BACH/utils/types.h"

using namespace std;

namespace BACH
{
	
    struct TreePointEntry{
        uint16_t field_type_index;//代表这个字段在CollectionSchema的field_index中的索引
        uint16_t begin;//代表这个字段在string中的起始位置
        uint16_t end;//代表这个字段在string中的结束位置
        //[begin,end)
    };

    // 文档条目
	struct DocumentEntry
	{
		doc_id_t doc_id;           // 集合内文档ID
		document_t content;        // JSON字符串
		time_t timestamp;          // 时间戳（版本标识）
		bool deleted;              // 删除标记
		idx_t prev_version;        // 指向旧版本的pool索引，NONE表示无旧版本
        vector<vector<uint16_t>> json_tree; //json_tree[i]数组代表json_field_pool中的第i个元素的子节点在json_field_pool中的索引
        vector<TreePointEntry> json_field_pool;

		DocumentEntry() : doc_id(0), timestamp(0), deleted(false), prev_version(NONEINDEX), json_tree(), json_field_pool() {}
		DocumentEntry(doc_id_t id, const document_t& doc, time_t ts, idx_t prev = NONEINDEX)
			: doc_id(id), content(doc), timestamp(ts), deleted(false), prev_version(prev), json_tree(), json_field_pool() {}

		size_t get_memory_usage() const {
			size_t usage = sizeof(DocumentEntry) + content.size();

			// 计算json_tree的内存占用
			usage += json_tree.capacity() * sizeof(vector<uint16_t>);
			for (const auto& subtree : json_tree) {
				usage += subtree.capacity() * sizeof(uint16_t);
			}

			// 计算json_field_pool的内存占用
			usage += json_field_pool.capacity() * sizeof(TreePointEntry);

			return usage;
		}

		// 解析JSON并构建树结构，返回主键值
		PrimaryKeyValue parse_doc_value(const std::string& json_str, const struct CollectionSchema* schema);

		// 对json_tree进行排序，按照field_type_index排序
		void sort_json_tree();

		// 将当前entry与另外一个entry进行合并
		std::shared_ptr<DocumentEntry> merger_entry(std::shared_ptr<DocumentEntry> other_entry);

	private:
		// 比较两个子树的辅助函数
		bool compare_subtrees(uint16_t a, uint16_t b) const;

		// 递归解析JSON对象
		void parse_json_object(const std::string& json_str, size_t& pos, size_t father_pos,
							   const struct CollectionSchema* schema, std::vector<std::string>& pk_values,
							   const std::string& prefix = "", size_t& pk_begin_pos_in_nested_object = 0, size_t& pk_end_pos_in_nested_object = 0);
	};
}
