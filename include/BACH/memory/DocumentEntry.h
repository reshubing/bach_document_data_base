#pragma once

#include <cstdint>
#include <string>
#include "BACH/utils/types.h"

namespace BACH
{
	// 文档条目
	struct DocumentEntry
	{
		doc_id_t doc_id;           // 集合内文档ID
		document_t content;        // JSON字符串（去除主键后的内容）
		time_t timestamp;          // 时间戳（版本标识）
		bool deleted;              // 删除标记
		idx_t prev_version;        // 指向旧版本的pool索引，NONE表示无旧版本

		DocumentEntry() : doc_id(0), timestamp(0), deleted(false), prev_version(NONEINDEX) {}
		DocumentEntry(doc_id_t id, const document_t& doc, time_t ts, idx_t prev = NONEINDEX)
			: doc_id(id), content(doc), timestamp(ts), deleted(false), prev_version(prev) {}

		size_t get_memory_usage() const {
			return sizeof(DocumentEntry) + content.size();
		}
	};
}
