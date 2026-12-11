#include "BLEND/db/Transaction.h"
#include "BLEND/memory/DocumentCollectionManager.h"
#include "BLEND/sstable/Version.h"
#include "BLEND/sstable/DocumentSSTableParser.h"
#include "BLEND/utils/utils.h"
#include <algorithm>
#include <charconv>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <map>
#include <queue>
#include <memory>
#include <shared_mutex>
#include <immintrin.h>
#include <ctime>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <string_view>
#include <system_error>
#include <cstring>
#include <cstdlib>
namespace BLEND
{
// 查询路径 mask 快速路径 / 慢速回退 全局计数器
std::atomic<size_t> g_query_lca_fast{0};
std::atomic<size_t> g_query_lca_fallback{0};
std::atomic<size_t> g_query_y_fast{0};
std::atomic<size_t> g_query_y_fallback{0};
std::atomic<size_t> g_get_doc_fields_raw_calls{0};

thread_local QueryStageProfile* g_query_stage_profile = nullptr;

namespace {
struct QueryStageTimer {
	const char* name;
	bool enabled;
	std::chrono::steady_clock::time_point start;
	QueryStageTimer(const char* n) : name(n), enabled(g_query_stage_profile != nullptr),
		start(enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
	~QueryStageTimer() {
		if (!enabled || !g_query_stage_profile) return;
		const double ms = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now() - start).count() / 1e6;
		g_query_stage_profile->add(name, ms);
	}
};

class LogicalElementSelection {
public:
	bool contains(doc_id_t doc_id, uint32_t position) const {
		auto doc = doc_to_slot.find(doc_id);
		if (doc == doc_to_slot.end()) return false;
		const auto& bits = docs[doc->second].bits;
		const size_t word = static_cast<size_t>(position) / 64;
		return word < bits.size() && (bits[word] & (uint64_t{1} << (position % 64))) != 0;
	}

	bool test_and_set(doc_id_t doc_id, uint32_t position) {
		auto [it, inserted] = doc_to_slot.emplace(doc_id, docs.size());
		if (inserted) docs.push_back(DocBits{doc_id, {}});
		auto& bits = docs[it->second].bits;
		const size_t word = static_cast<size_t>(position) / 64;
		const uint64_t mask = uint64_t{1} << (position % 64);
		if (bits.size() <= word) bits.resize(word + 1, 0);
		if (bits[word] & mask) {
			++duplicates;
			return false;
		}
		bits[word] |= mask;
		++selected;
		return true;
	}

	void note_duplicate() { ++duplicates; }
	uint64_t cardinality() const { return selected; }
	uint64_t duplicate_count() const { return duplicates; }

private:
	struct DocBits {
		doc_id_t doc_id;
		std::vector<uint64_t> bits;
	};
	std::unordered_map<doc_id_t, size_t> doc_to_slot;
	std::vector<DocBits> docs;
	uint64_t selected = 0;
	uint64_t duplicates = 0;
};

bool is_numeric_field_type(FieldType type) {
	switch (type) {
	case FieldType::INT64:
	case FieldType::INT32:
	case FieldType::UINT8:
	case FieldType::DOUBLE:
	case FieldType::BOOL:
	case FieldType::TIMESTAMP:
		return true;
	default:
		return false;
	}
}

bool parse_double_span(std::string_view text, double& value) {
	if (text.empty()) return false;
	auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value,
		std::chars_format::general);
	return error == std::errc{} && end == text.data() + text.size();
}

bool parse_memory_numeric_value(FieldType type, std::string_view text, double& value) {
	if (type == FieldType::BOOL) {
		if (text == "true") { value = 1.0; return true; }
		if (text == "false") { value = 0.0; return true; }
	}
	return parse_double_span(text, value);
}

bool read_numeric_value(DocumentSSTableParser& parser, FieldType type,
	field_type_t field_id, field_value_pos_in_columnar_data_t position,
	time_t read_epoch, double& value)
{
	switch (type) {
	case FieldType::DOUBLE: {
		auto [ok, result] = parser.getSpecialPositionFieldValue<double>(field_id, position, read_epoch);
		if (!ok) return false;
		value = result;
		return true;
	}
	case FieldType::INT32: {
		auto [ok, result] = parser.getSpecialPositionFieldValue<int32_t>(field_id, position, read_epoch);
		if (!ok) return false;
		value = static_cast<double>(result);
		return true;
	}
	case FieldType::UINT8:
	case FieldType::BOOL: {
		auto [ok, result] = parser.getSpecialPositionFieldValue<uint8_t>(field_id, position, read_epoch);
		if (!ok) return false;
		value = static_cast<double>(result);
		return true;
	}
	case FieldType::INT64:
	case FieldType::TIMESTAMP: {
		auto [ok, result] = parser.getSpecialPositionFieldValue<int64_t>(field_id, position, read_epoch);
		if (!ok) return false;
		value = static_cast<double>(result);
		return true;
	}
	default:
		return false;
	}
}

// Narrow update diagnostics used while validating partial-update materialization.
// The environment value is a primary-key string (for this workload, c_id).
bool debug_update_doc(const DocumentEntry& entry, const std::string& primary_key,
	const char* stage) {
	const char* target = std::getenv("BLEND_DEBUG_UPDATE_CID");
	if (!target || primary_key != target) return false;
	auto count = [&](field_type_t fid) -> size_t {
		return entry.positions_by_field_id.size() > fid
			? entry.positions_by_field_id[fid].size() : 0;
	};
	std::cerr << "[update-debug] stage=" << stage
		<< " doc=" << entry.doc_id
		<< " ts=" << entry.timestamp
		<< " deleted=" << entry.deleted
		<< " nodes=" << entry.json_field_pool.size()
		<< " f13=" << count(13) << " f21=" << count(21)
		<< " f25=" << count(25) << " f28=" << count(28)
		<< " f44=" << count(44) << " f66=" << count(66)
		<< " f67=" << count(67) << " f73=" << count(73) << "\n";
	return true;
}
}
	Transaction::Transaction(time_t _write_epoch, time_t _read_epoch,
		DB* db, Version* _version, time_t pos) :
		write_epoch(_write_epoch), read_epoch(_read_epoch), db(db), version(_version), time_pos(pos) {}
	Transaction::Transaction(Transaction&& txn) :
		write_epoch(txn.write_epoch), read_epoch(txn.read_epoch),
		db(txn.db), version(txn.version), time_pos(txn.time_pos),
		query_layout(std::move(txn.query_layout)), query_parsers(std::move(txn.query_parsers))
	{
		txn.valid = false;
	}
	Transaction::~Transaction()
	{
		if (valid)
		{
			version->DecRef();
			if (write_epoch != MAXTIME)
			{
				db->write_epoch_table.erase(time_pos);
				db->ProgressReadVersion();
			}
		}
	}
	doc_id_t Transaction::AddDocument(collection_id_t collection_id, document_t document)
	{
		if (write_epoch == MAXTIME)
		{
			return MAXDOCID;
		}
		// 使用 MemoryManager 的 PutDocument 方法，这样可以触发内存检查和 flush
		return db->Memtable->PutDocument(collection_id, document, write_epoch);
	}
	// ==================== mergeTraverse 归并遍历（单层）====================
	// 对某一存储层：为 update_tree 的非叶子(lca)节点解析对齐 pk。
	// - 叶子：仅按 field_id 匹配，命中即 markLeafDone（用于 weight 剪枝，不影响 pk）。
	// - 非叶子(lca)：累计 group_max_pk（同父同字段已存在最大 pk），按业务key匹配；
	//   命中则记录 resolved_pk（首个命中的最新层为准）并递归深入；miss 不做任何标记，
	//   留待更深层或最终的 assignLcaPks 追加处理（partial version 正确性要求）。
	void Transaction::mergeTraverse(
		UpdateTree& update_tree,
		size_t update_node_idx,
		StorageTreeView& storage_view,
		size_t storage_node_idx)
	{
		auto& unode = update_tree.nodes[update_node_idx];
		for (size_t child_idx : unode.children) {
			auto& uchild = update_tree.nodes[child_idx];
			if (uchild.is_leaf) {
				if (uchild.found) continue;
				int storage_child_idx = storage_view.findChild(
					storage_node_idx, uchild.field_id, 0);
				if (storage_child_idx != -1) {
					update_tree.markLeafDone(child_idx);
				}
				// miss：留待更深层/收尾，不标记
			} else {
				// 该子树已无待处理叶子（全部命中，且必含 nested_pk 叶子）→ 无新增，可跳过
				if (uchild.weight == 0) continue;
				// 累计该 (parent, field) 下存储层已存在的最大对齐 pk（跨层取最大）
				int64_t layer_max = storage_view.getMaxChildPk(
					storage_node_idx, uchild.field_id);
				if (layer_max > uchild.group_max_pk) uchild.group_max_pk = layer_max;
				// 有业务键：按业务key匹配；无业务键（NO_NESTED_PK）：按数组位置匹配。
				int storage_child_idx;
				if (storage_view.getNestedPk(uchild.field_id) == CollectionSchema::NO_NESTED_PK) {
					storage_child_idx = storage_view.findChildByIndex(
						storage_node_idx, uchild.field_id, uchild.ordinal);
				} else {
					storage_child_idx = storage_view.findChild(
						storage_node_idx, uchild.field_id, uchild.pk_value);
				}
				if (storage_child_idx != -1) {
					if (!uchild.pk_resolved) {
						uchild.pk_resolved = true;
						uchild.resolved_pk = storage_view.getNodePk(
							static_cast<size_t>(storage_child_idx));
					}
					// 递归深入，解析更深层 lca 的对齐信息
					mergeTraverse(update_tree, child_idx,
					              storage_view, static_cast<size_t>(storage_child_idx));
				}
				// miss：该元素不在本层，留待更深层；各层均未命中则为新增
			}
		}
	}
	// ==================== assignLcaPks 收尾：写回对齐 pk ====================
	// 遍历所有存储层后调用。为 update_entry 的每个非叶子(lca)节点确定最终对齐 pk：
	//   - resolved（已匹配已有元素）：复用 resolved_pk；
	//   - 未匹配（新增）：按 update 顺序追加 group_max_pk+1、+2 ...（同父同字段各自计数）。
	// 结果写入 entry.json_field_pool[idx].begin（lca 的对齐 pk 存于 begin）。
	void Transaction::assignLcaPks(
		UpdateTree& update_tree, DocumentEntry& entry, size_t update_node_idx)
	{
		auto& node = update_tree.nodes[update_node_idx];
		// 1) 计算每个 field 分组的新增起始 pk 基准 = 组内 group_max_pk 最大值 + 1
		//    （同父同字段的子节点在遍历中累计到相同的 group_max_pk，这里取 max 以防边界差异）
		std::unordered_map<field_type_t, int64_t> next_new_pk;
		for (size_t child_idx : node.children) {
			auto& c = update_tree.nodes[child_idx];
			if (c.is_leaf) continue;
			auto it = next_new_pk.find(c.field_id);
			if (it == next_new_pk.end()) next_new_pk[c.field_id] = c.group_max_pk;
			else if (c.group_max_pk > it->second) it->second = c.group_max_pk;
		}
		for (auto& kv : next_new_pk) kv.second += 1; // group_max+1 作为首个新增 pk（无已有时为 0）
		// 2) 按 update 顺序为每个 lca 子节点写回对齐 pk，并递归深入
		for (size_t child_idx : node.children) {
			auto& c = update_tree.nodes[child_idx];
			if (c.is_leaf) continue;
			uint32_t pk;
			if (c.pk_resolved) {
				pk = c.resolved_pk;
			} else {
				pk = static_cast<uint32_t>(next_new_pk[c.field_id]);
				next_new_pk[c.field_id] += 1;
			}
			if (c.entry_pool_index < entry.json_field_pool.size()) {
				entry.json_field_pool[c.entry_pool_index].begin = pk;
			}
			assignLcaPks(update_tree, entry, child_idx);
		}
	}
// ==================== 局部更新合并：构建完整树 ====================
// 设计目标：把旧版本的完整树结构与 partial update 的树合并，写出"自包含完整树"的新版本。
//   - 非叶子(lca/GROUPARRAY)节点：保留旧版本的全部元素（按 pk 对齐），
//     并追加 update 中新增的元素（pk = group_max+1），实现 lca 并集（如 [1,2,3,4]+[5] => [1,2,3,4,5]）。
//   - 已有元素的叶子：update 中出现的用更新值，未出现的保留旧值。
//   - 新增元素缺失的 schema 叶子：置 null（end=0xFFFF）。
//
// 这样每个新版本 entry 自身持有完整的 lca 结构，消除 L0 的 n_docs_with_lca != doc_count 回退。
namespace {
// null 叶子的 end 标记使用 DocumentEntry.h 中的公共常量 NULL_LEAF_END（0xFFFF）
// 返回 schema 中某字段的直接子字段 id 列表（按声明顺序）。
std::vector<field_type_t> getSchemaChildren(const CollectionSchema* schema, field_type_t fid) {
	std::vector<field_type_t> children;
	if (!schema || fid >= schema->pre.size()) return children;
	for (size_t c = 0; c < schema->pre.size(); ++c) {
		if (schema->pre[c] != SIZE_MAX && static_cast<field_type_t>(schema->pre[c]) == fid) {
			children.push_back(static_cast<field_type_t>(c));
		}
	}
	return children;
}
// 合并树构建器：增量构建 json_tree / json_field_pool / pre / content / positions_by_field_id。
struct MergedBuilder {
	const CollectionSchema* schema;
	std::vector<std::vector<uint16_t>> json_tree;
	std::vector<TreePointEntry> json_field_pool;
	std::vector<uint16_t> pre;
	std::string content;
	std::vector<std::vector<size_t>> positions_by_field_id;
	std::vector<DocumentEntry::LeafSlice> inherited_values;
	std::vector<bool> copied_columns;
	explicit MergedBuilder(const CollectionSchema* s, const DocumentEntry& patch) : schema(s) {
		if (!s) return;
		positions_by_field_id.resize(s->fields.size());
		if (!DocumentEntry::partial_column_updates_enabled()) return;
		copied_columns.resize(s->fields.size());
		for (const auto& node : patch.json_field_pool) {
			if (node.field_type_index < copied_columns.size() && s->is_leaf[node.field_type_index] &&
			    node.end != NULL_LEAF_END) copied_columns[node.field_type_index] = true;
		}
	}
	// 发射一个节点，返回其在 json_field_pool 中的索引。parent_idx==(uint16_t)-1 表示虚拟根。
	uint16_t emitNode(field_type_t fid, uint32_t begin, uint32_t end, uint16_t parent_idx) {
		uint16_t idx = static_cast<uint16_t>(json_field_pool.size());
		json_field_pool.push_back({fid, begin, end});
		json_tree.push_back({});
		pre.push_back(parent_idx);
		if (parent_idx != static_cast<uint16_t>(-1)) {
			json_tree[parent_idx].push_back(idx);
		}
		if (fid != static_cast<field_type_t>(-1) && schema && fid < positions_by_field_id.size()) {
			positions_by_field_id[fid].push_back(idx);
		}
		return idx;
	}
};
// 在 update_tree 的某节点子节点中查找显式提供且非 null 的叶子节点。
// UpdateTree 建树前会按 schema 补齐缺失叶子；这些补全 null 不是 partial
// update 的覆盖值，必须让旧版本值继续生效。
size_t findUpdateLeaf(const UpdateTree& ut, const DocumentEntry& update_entry,
                      size_t unode, field_type_t fid) {
	if (unode >= ut.nodes.size()) return SIZE_MAX;
	for (size_t c : ut.nodes[unode].children) {
		if (!ut.nodes[c].is_leaf || ut.nodes[c].field_id != fid) continue;
		if (ut.nodes[c].entry_pool_index >= update_entry.json_field_pool.size()) continue;
		const auto& leaf = update_entry.json_field_pool[ut.nodes[c].entry_pool_index];
		if (leaf.end == NULL_LEAF_END) continue;
		return c;
	}
	return SIZE_MAX;
}
// 在 update_tree 的某节点子节点中查找 field_id + resolved_pk 匹配的非叶子(lca)节点。
size_t findUpdateLca(const UpdateTree& ut, size_t unode, field_type_t fid, uint32_t pk) {
	if (unode >= ut.nodes.size()) return SIZE_MAX;
	for (size_t c : ut.nodes[unode].children) {
		const auto& n = ut.nodes[c];
		if (!n.is_leaf && n.field_id == fid && n.pk_resolved && n.resolved_pk == pk) return c;
	}
	return SIZE_MAX;
}
void emitUntouchedLeaf(const DocumentEntry& old_entry, const TreePointEntry& leaf,
                       uint16_t parent_merged, MergedBuilder& mb) {
	if (leaf.end == NULL_LEAF_END) {
		mb.emitNode(leaf.field_type_index, 0, NULL_LEAF_END, parent_merged);
		return;
	}
	if (!mb.copied_columns.empty() && !mb.copied_columns[leaf.field_type_index]) {
		auto slice = leaf.end == REF_LEAF_END ? old_entry.inherited_values.at(leaf.begin)
			: DocumentEntry::LeafSlice{old_entry.shared_content, leaf.begin, leaf.end};
		if (slice.bytes && slice.begin <= slice.end && slice.end <= slice.bytes->size()) {
			const auto idx = static_cast<uint32_t>(mb.inherited_values.size());
			mb.inherited_values.push_back(std::move(slice));
			mb.emitNode(leaf.field_type_index, idx, REF_LEAF_END, parent_merged);
			return;
		}
	}
	const auto begin = static_cast<uint32_t>(mb.content.size());
	mb.content.append(old_entry.read_leaf_value(leaf));
	mb.emitNode(leaf.field_type_index, begin, static_cast<uint32_t>(mb.content.size()), parent_merged);
}
void emitLeafValue(const DocumentEntry& source, const TreePointEntry& leaf,
                   uint16_t parent_merged, MergedBuilder& mb) {
	if (leaf.end == NULL_LEAF_END) {
		mb.emitNode(leaf.field_type_index, 0, NULL_LEAF_END, parent_merged);
		return;
	}
	std::string value = source.read_leaf_value(leaf);
	uint32_t begin = static_cast<uint32_t>(mb.content.size());
	mb.content.append(value);
	mb.emitNode(leaf.field_type_index, begin, static_cast<uint32_t>(mb.content.size()), parent_merged);
}
// Emit a schema-complete null subtree for a newly materialized container.
// GROUPARRAY placeholders are real logical occurrences in the columnar layout:
// they carry no value themselves, but keep every descendant leaf aligned with
// the enclosing LCA occurrence through its null mask.
void emitNullSubtree(field_type_t field_id, const CollectionSchema* schema,
                     uint16_t parent_merged, MergedBuilder& mb) {
	if (!schema || field_id >= schema->fields.size()) return;
	uint16_t node = mb.emitNode(field_id, 0, 0, parent_merged);
	if (field_id >= schema->is_leaf.size() || schema->is_leaf[field_id]) return;
	for (field_type_t child : getSchemaChildren(schema, field_id)) {
		if (child < schema->is_leaf.size() && schema->is_leaf[child]) {
			mb.emitNode(child, 0, NULL_LEAF_END, node);
		} else {
			emitNullSubtree(child, schema, node, mb);
		}
	}
}
// Copy an untouched old subtree verbatim so every memory/SSTable version is a
// self-contained logical document and never requires cross-layer null filling.
void copyOldSubtreeNullLeaves(const DocumentEntry& old_entry, size_t old_node,
                              uint16_t parent_merged, MergedBuilder& mb) {
	const auto& old_tpe = old_entry.json_field_pool[old_node];
	bool is_leaf = (old_node >= old_entry.json_tree.size() || old_entry.json_tree[old_node].empty());
	if (is_leaf) {
		emitUntouchedLeaf(old_entry, old_tpe, parent_merged, mb);
		return;
	}
	uint16_t merged_lca = mb.emitNode(old_tpe.field_type_index, old_tpe.begin, 0, parent_merged);
	for (uint16_t c : old_entry.json_tree[old_node]) {
		copyOldSubtreeNullLeaves(old_entry, c, merged_lca, mb);
	}
}
// 为 update 中新增的 lca 元素构建完整子树：update 提供的叶子用更新值，schema 定义但 update 缺失的叶子置 null。
void buildNewLcaSubtree(const UpdateTree& update_tree, size_t update_node,
                        const DocumentEntry& update_entry, const CollectionSchema* schema,
                        uint16_t parent_merged, MergedBuilder& mb) {
	const auto& un = update_tree.nodes[update_node];
	const auto& u_tpe = update_entry.json_field_pool[un.entry_pool_index];
	uint16_t merged_lca = mb.emitNode(un.field_id, u_tpe.begin, 0, parent_merged);
	auto schema_children = getSchemaChildren(schema, un.field_id);
	for (field_type_t child_fid : schema_children) {
		bool is_leaf_field = (child_fid < schema->is_leaf.size()) && schema->is_leaf[child_fid];
		// 收集该 field_id 的所有 update 子节点（GROUPARRAY 可能有多个元素）
		std::vector<size_t> uchildren;
		for (size_t c : un.children) {
			if (update_tree.nodes[c].field_id == child_fid) uchildren.push_back(c);
		}
		if (is_leaf_field) {
			if (!uchildren.empty()) {
				const auto& ucn = update_tree.nodes[uchildren[0]];
				const auto& ut = update_entry.json_field_pool[ucn.entry_pool_index];
				emitLeafValue(update_entry, ut, merged_lca, mb);
			} else {
				mb.emitNode(child_fid, 0, NULL_LEAF_END, merged_lca);
			}
		} else {
			// GROUP/GROUPARRAY：发射所有 update 元素（均为新增）。对于
			// 新增 LCA 中缺失的 GROUPARRAY，按完整文档设计补一个占位
			// occurrence，并递归补齐 null leaf；partial update 顶层未触及
			// 的数组不会走到这里。
			if (uchildren.empty()) {
				emitNullSubtree(child_fid, schema, merged_lca, mb);
			} else {
				for (size_t uc : uchildren) {
					buildNewLcaSubtree(update_tree, uc, update_entry, schema, merged_lca, mb);
				}
			}
		}
	}
}
// 合并 old_node 的子节点与 update_node 的子节点（update_node==SIZE_MAX 表示无 update 覆盖）。
// 处理：旧子节点（叶子覆盖/null，lca 递归合并）+ 追加 update 新增子节点。
void mergeChildren(const DocumentEntry& old_entry, size_t old_node,
                   const UpdateTree& update_tree, size_t update_node,
                   const DocumentEntry& update_entry, const CollectionSchema* schema,
                   uint16_t parent_merged, MergedBuilder& mb);
// 合并单个旧节点（发射该节点及其子树），uchild 为匹配的 update 节点（SIZE_MAX 表示无匹配）。
void mergeOne(const DocumentEntry& old_entry, size_t old_node,
              const UpdateTree& update_tree, size_t uchild,
              const DocumentEntry& update_entry, const CollectionSchema* schema,
              uint16_t parent_merged, MergedBuilder& mb) {
	const auto& old_tpe = old_entry.json_field_pool[old_node];
	bool is_leaf = (old_node >= old_entry.json_tree.size() || old_entry.json_tree[old_node].empty());
	if (is_leaf) {
		if (uchild != SIZE_MAX) {
			const auto& un = update_tree.nodes[uchild];
			const auto& u_tpe = update_entry.json_field_pool[un.entry_pool_index];
			emitLeafValue(update_entry, u_tpe, parent_merged, mb);
		} else {
			emitUntouchedLeaf(old_entry, old_tpe, parent_merged, mb);
		}
		return;
	}
	// 非叶子(lca)：保留旧 pk
	uint16_t merged_lca = mb.emitNode(old_tpe.field_type_index, old_tpe.begin, 0, parent_merged);
	if (uchild == SIZE_MAX) {
		// update 未触及该 lca 元素：完整保留旧结构和旧叶子值。
		for (uint16_t c : old_entry.json_tree[old_node]) {
			copyOldSubtreeNullLeaves(old_entry, c, merged_lca, mb);
		}
	} else {
		mergeChildren(old_entry, old_node, update_tree, uchild, update_entry, schema, merged_lca, mb);
	}
}
void mergeChildren(const DocumentEntry& old_entry, size_t old_node,
                   const UpdateTree& update_tree, size_t update_node,
                   const DocumentEntry& update_entry, const CollectionSchema* schema,
                   uint16_t parent_merged, MergedBuilder& mb) {
	std::set<size_t> matched;
	const auto& old_children = (old_node < old_entry.json_tree.size())
		? old_entry.json_tree[old_node] : std::vector<uint16_t>{};
	for (uint16_t child : old_children) {
		const auto& child_tpe = old_entry.json_field_pool[child];
		bool child_is_leaf = (child >= old_entry.json_tree.size() || old_entry.json_tree[child].empty());
		size_t uchild = SIZE_MAX;
		if (child_is_leaf) {
			uchild = findUpdateLeaf(update_tree, update_entry, update_node, child_tpe.field_type_index);
		} else {
			uchild = findUpdateLca(update_tree, update_node, child_tpe.field_type_index, child_tpe.begin);
		}
		if (uchild != SIZE_MAX) matched.insert(uchild);
		mergeOne(old_entry, child, update_tree, uchild, update_entry, schema, parent_merged, mb);
	}
	// 追加 update 中新增的子节点（未匹配到旧节点的）
	if (update_node < update_tree.nodes.size()) {
		for (size_t uchild : update_tree.nodes[update_node].children) {
			if (matched.count(uchild)) continue;
			const auto& un = update_tree.nodes[uchild];
			if (un.is_leaf) {
				// Schema-completed null means "not supplied" for a partial update;
				// do not append a duplicate null leaf beside the old value.
				if (un.entry_pool_index >= update_entry.json_field_pool.size()) continue;
				const auto& leaf = update_entry.json_field_pool[un.entry_pool_index];
				if (leaf.end == NULL_LEAF_END) continue;
			}
			if (!un.is_leaf) {
				buildNewLcaSubtree(update_tree, uchild, update_entry, schema, parent_merged, mb);
			} else {
				const auto& u_tpe = update_entry.json_field_pool[un.entry_pool_index];
				emitLeafValue(update_entry, u_tpe, parent_merged, mb);
			}
			matched.insert(uchild);
		}
	}
}
// 构建合并后的完整 DocumentEntry。
std::shared_ptr<DocumentEntry> buildMergedCompleteEntry(
    const DocumentEntry& old_entry,
    const DocumentEntry& update_entry,
    const UpdateTree& update_tree,
    const CollectionSchema* schema)
{
	auto result = std::make_shared<DocumentEntry>();
	result->doc_id = old_entry.doc_id;
	result->timestamp = update_entry.timestamp;
	result->deleted = false;
	result->prev_version = NONEINDEX; // add_document 会重设
	MergedBuilder mb(schema, update_entry);
	// 虚拟根节点（field_id=-1）
	mb.emitNode(static_cast<field_type_t>(-1), 0, 0, static_cast<uint16_t>(-1));
	// 合并根的子节点（旧完整树 + update 覆盖/新增）
	mergeChildren(old_entry, 0, update_tree, 0, update_entry, schema, 0, mb);
	result->json_tree = std::move(mb.json_tree);
	result->json_field_pool = std::move(mb.json_field_pool);
	result->pre = std::move(mb.pre);
	result->content = std::move(mb.content);
	result->positions_by_field_id = std::move(mb.positions_by_field_id);
	result->inherited_values = std::move(mb.inherited_values);
	return result;
}
} // anonymous namespace
std::shared_ptr<const DocumentEntry> Transaction::lookupDocument(
	DocumentCollection* collection, doc_id_t doc_id, time_t timestamp, bool latest)
{
	std::shared_ptr<DocumentShard> active;
	std::vector<PendingShardInfo> pending;
	auto release = [](Version* v) { v->DecRef(); };
	std::unique_ptr<Version, decltype(release)> view(nullptr, release);
	{
		std::shared_lock<wp_shared_mutex> lock(db->version_mutex);
		auto* selected = latest ? db->GetCurrentVersion() : version;
		selected->AddRef();
		view.reset(selected);
		active = collection->get_active_shard();
		pending = selected->GetPendingShards();
	}
	auto from_memory = [doc_id, timestamp](const std::shared_ptr<DocumentShard>& shard)
		-> std::shared_ptr<const DocumentEntry> {
		std::shared_lock<wp_shared_mutex> lock(shard->mutex);
		const auto* entry = shard->get_entry_unsafe(doc_id);
		while (entry && entry->timestamp > timestamp) {
			entry = entry->prev_version == NONEINDEX ? nullptr : &shard->doc_pool[entry->prev_version];
		}
		return entry ? std::shared_ptr<const DocumentEntry>(shard, entry) : nullptr;
	};
	if (auto entry = from_memory(active)) return entry;
	for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
		if (it->collection_id == collection->collection_id) {
			if (auto entry = from_memory(it->shard)) return entry;
		}
	}
	for (VersionIterator it(view.get(), collection->collection_id, doc_id); !it.End(); it.next()) {
		auto* file = it.GetFile();
		if (file->filter && (doc_id < file->doc_id_b ||
		    doc_id - file->doc_id_b >= file->filter->size() || !(*file->filter)[doc_id - file->doc_id_b])) continue;
		DocumentSSTableParser parser(db->ReaderCaches->find(file), db->options, collection->schema);
		if (auto entry = parser.getDocumentEntry(doc_id)) {
			if (!entry->deleted && latest && DocumentEntry::partial_column_updates_enabled()) entry->freeze_content();
			return entry;
		}
	}
	return nullptr;
}
// ==================== UpdateDocument 更新文档 ====================
void Transaction::UpdateDocument(collection_id_t collection_id, document_t document)
	{
		if (write_epoch == MAXTIME) {
			return;
		}
		// 1. 获取集合和 Schema
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			std::cerr << "Collection not found: " << collection_id << std::endl;
			return;
		}
		auto schema = collection->schema.get();
		if (!schema) {
			std::cerr << "Schema not found for collection: " << collection_id << std::endl;
			return;
		}
		// 2. 解析 update JSON → DocumentEntry，提取主键
		DocumentEntry update_entry(0, document, write_epoch);
	// Partial update 中未提供的 GROUPARRAY 不能自动变成新增数组元素；
	// 明确新增的 LCA 元素由 buildNewLcaSubtree 按完整文档设计补齐。
	PrimaryKeyValue primary_key = update_entry.parse_doc_value(document, schema, false);
	debug_update_doc(update_entry, primary_key, "update-entry");
		// 3. 查找 doc_id
		doc_id_t doc_id = collection->find_doc_id_by_primary_key(primary_key);
		if (doc_id == 0) {
			std::cerr << "Document with primary key not found for update" << std::endl;
			return;
		}
		// 4. 构建 UpdateTree（带权重）
		UpdateTree update_tree;
		update_tree.buildFromEntry(update_entry, schema);
		if (update_tree.nodes.empty()) {
			std::cerr << "Failed to build UpdateTree from entry" << std::endl;
			return;
		}
		auto old_entry = lookupDocument(collection.get(), doc_id, MAXTIME, true);
		if (!old_entry || old_entry->deleted) return;
		MemoryTreeView old_view(old_entry.get(), schema);
		mergeTraverse(update_tree, 0, old_view, 0);
		assignLcaPks(update_tree, update_entry, 0);
		auto merged = buildMergedCompleteEntry(*old_entry, update_entry, update_tree, schema);
		debug_update_doc(*merged, primary_key, "merged-entry");
		collection->add_document(*merged, doc_id, write_epoch, false, primary_key);
}

	// ==================== 位置式局部更新（无业务键 schema） ====================
	// 用内部 doc_id 定位文档，用 (a_idx,b_idx) 沿无键 GROUPARRAY 的位置路径定位
	// 叶子。构造一个只含该路径的 update entry，复用与 JSON patch 相同的
	// mergeTraverse / assignLcaPks / buildMergedCompleteEntry 提交路径。
	void Transaction::UpdateDocumentAtPath(collection_id_t collection_id, doc_id_t doc_id,
		uint32_t a_idx, uint32_t b_idx, field_type_t leaf_field, uint64_t value)
	{
		if (write_epoch == MAXTIME) return;
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			std::cerr << "Collection not found: " << collection_id << std::endl;
			return;
		}
		auto schema = collection->schema.get();
		if (!schema || leaf_field >= schema->fields.size() || !schema->is_leaf[leaf_field]) {
			std::cerr << "UpdateDocumentAtPath: invalid leaf field" << std::endl;
			return;
		}

		// leaf 的祖先链：期望 leaf <- b <- a（两级 GROUPARRAY）。
		std::vector<field_type_t> chain;
		size_t cur = leaf_field;
		while (cur < schema->pre.size() && schema->pre[cur] != SIZE_MAX) {
			field_type_t parent = static_cast<field_type_t>(schema->pre[cur]);
			if (parent >= schema->fields.size()) break;
			chain.push_back(parent);
			cur = parent;
		}
		std::reverse(chain.begin(), chain.end());
		std::vector<size_t> repeated;
		for (size_t i = 0; i < chain.size(); ++i) {
			if (schema->fields[chain[i]].type == FieldType::GROUPARRAY) repeated.push_back(i + 1);
		}
		if (repeated.size() != 2) {
			std::cerr << "UpdateDocumentAtPath: expected a two-level repeated path" << std::endl;
			return;
		}
		chain.push_back(leaf_field);
		DocumentEntry update_entry(0, std::to_string(value), write_epoch);
		update_entry.content = std::to_string(value);
		update_entry.json_field_pool = {TreePointEntry{static_cast<uint16_t>(-1), 0u, 0u}};
		update_entry.json_tree.resize(chain.size() + 1);
		update_entry.pre = {static_cast<uint16_t>(-1)};
		update_entry.positions_by_field_id.resize(schema->fields.size());
		for (size_t i = 0; i < chain.size(); ++i) {
			const auto length = i + 1 == chain.size() ? static_cast<uint32_t>(update_entry.content.size()) : 0u;
			update_entry.json_field_pool.push_back(TreePointEntry{chain[i], 0u, length});
			update_entry.json_tree[i].push_back(i + 1);
			update_entry.pre.push_back(i);
			update_entry.positions_by_field_id[chain[i]].push_back(i + 1);
		}

		UpdateTree update_tree;
		update_tree.buildFromEntry(update_entry, schema);
		if (update_tree.nodes.size() != chain.size() + 1) {
			std::cerr << "UpdateDocumentAtPath: failed to build update tree" << std::endl;
			return;
		}
		update_tree.nodes[repeated[0]].ordinal = a_idx;
		update_tree.nodes[repeated[1]].ordinal = b_idx;

		auto old_entry = lookupDocument(collection.get(), doc_id, MAXTIME, true);
		if (!old_entry || old_entry->deleted) return;
		MemoryTreeView old_view(old_entry.get(), schema);
		mergeTraverse(update_tree, 0, old_view, 0);

		// 路径未命中（越界或结构缺失）时不提交，避免追加重复叶子。
		if (!update_tree.nodes.back().found) {
			std::cerr << "UpdateDocumentAtPath: path not found doc=" << doc_id
				<< " a=" << a_idx << " b=" << b_idx << " field=" << leaf_field << std::endl;
			return;
		}

		assignLcaPks(update_tree, update_entry, 0);
		auto merged = buildMergedCompleteEntry(*old_entry, update_entry, update_tree, schema);
		collection->add_document(*merged, doc_id, write_epoch, false, PrimaryKeyValue{});
	}

	void Transaction::DeleteDocument(collection_id_t collection_id, doc_id_t doc_id)
	{
		if (write_epoch == MAXTIME) {
			return;
		}
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			std::cerr << "Collection not found: " << collection_id << std::endl;
			return;
		}
		// 直接按 doc_id 在 active shard 写入删除标记（墓碑）版本。
		// 后续 flush/compaction 会将该墓碑落盘并沿 file_id 新旧序覆盖较旧数据。
		collection->delete_document_by_doc_id(doc_id, write_epoch);
	}
	std::shared_ptr<DocumentEntry> Transaction::GetDocument(Collection* collection, doc_id_t doc_id, time_t timestamp)
	{
		auto entry = lookupDocument(collection, doc_id, timestamp, timestamp == MAXTIME);
		if (!entry || entry->deleted) return nullptr;
		auto copy = std::make_shared<DocumentEntry>(*entry);
		copy->materialize_content();
		return copy;
	}
	size_t Transaction::GetDocumentCount(collection_id_t collection_id)
	{
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			return 0;
		}
		// TODO: 实现获取文档数量的逻辑
		return 0;
	}
	// 过滤x到y的文档，获取所有文档属性y的过滤结果(y还未过滤)
	template<typename T>
	std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y(Collection* collection, field_type_t field_id_x, field_type_t field_id_y,
		ValueFilter<T>& filter_x, std::vector<DiskXYResult>& disk_x_results, MemoryXYNodeInfo& memory_xy_node_info, time_t read_epoch,
		bool apply_x_filter, bool sync_layers,
		std::shared_ptr<BitmapExecutionContext> context, BitmapExprId expression_id)
	{
		/*
		1. 对内存进行关于属性x的过滤，并由过滤后的memory_xy_node_info得到memory_lca_node_info
		2. 对磁盘每层的DiskXYResult通过其中的parser.filter_columnar_data_by_bitmap_from_x_to_lca获得DiskLcaResult（会通过bitmap_x进行过滤以及生成对应的bitmap_lca）
		3. 对内存和磁盘的过滤结果进行互通，即通过sync_multi_layer_doc_ids函数，对多层出现的doc_id进行互通
		4. 对内存互通完的memory_lca_node_info通过get_memory_xy_node_info_from_memory_lca_node_info得到memory_xy_node_info
		5. 对磁盘层互通完的DiskLcaResult通过parser.filter_columnar_data_by_bitmap_from_lca_to_y得到DiskXYResult（会通过bitmap_lca进行生成对应的bitmap_y(不包括null，未进行属性y上的过滤)）
		 */
		auto schema = collection->schema;
		if (!schema) {
			std::throw_with_nested(std::runtime_error("Schema not found"));
			return std::make_pair(MemoryXYNodeInfo(), std::vector<DiskXYResult>());
		}
		collection_id_t collection_id = collection->collection_id;
		field_type_t field_id_lca = collection->schema->getLCA(field_id_x, field_id_y);
		const bool memo_eligible = context && expression_id != 0 && !apply_x_filter &&
			std::getenv("BLEND_DISABLE_LCA_MEMO") == nullptr;
		ProjectionMemoKey memo_key{expression_id, field_id_lca};
		std::shared_ptr<MemoryLcaNodeInfo> memory_lca_node_info;
		std::vector<DiskLcaResult> disk_lca_results;
		bool memo_hit = false;
		if (memo_eligible) {
			QueryStageTimer memo_lookup("projection_memo_lookup");
			auto it = context->lca_memo.find(memo_key);
			if (it != context->lca_memo.end() && it->second && it->second->memory && it->second->disk) {
				QueryStageTimer memo_restore("projection_memo_restore");
				memory_lca_node_info = std::make_shared<MemoryLcaNodeInfo>(*it->second->memory);
				disk_lca_results = *it->second->disk;
				memo_hit = true;
				if (g_query_stage_profile) {
					uint64_t copied = memory_lca_node_info->lca_index_in_json_field_pool.size() *
						sizeof(std::pair<uint16_t, bool>);
					for (const auto& level : disk_lca_results) {
						for (const auto& bitmap : level.bitmap_lca) copied += bitmap.size() * sizeof(uint64_t);
						for (const auto& bitmap : level.bitmap_lca_to_root) copied += bitmap.size() * sizeof(uint64_t);
					}
					g_query_stage_profile->add_counter("projection_memo_hits", 1);
					g_query_stage_profile->add_counter("projection_memo_sync_skips", sync_layers ? 1 : 0);
					g_query_stage_profile->add_counter("projection_memo_copy_bytes", copied);
				}
			}
		}
		if (!memo_hit) {
			if (memo_eligible && g_query_stage_profile)
				g_query_stage_profile->add_counter("projection_memo_misses", 1);
			// 1. 对内存进行关于属性x的过滤，并由过滤后的memory_xy_node_info得到memory_lca_node_info
			std::unique_ptr<QueryStageTimer> stage_memory_x;
			if (g_query_stage_profile) stage_memory_x = std::make_unique<QueryStageTimer>("memory_x_filter");
			memory_lca_node_info = get_memory_lca_node_info_from_memory_xy_node_info(
				collection, memory_xy_node_info, field_id_x, field_id_lca,
				filter_x, read_epoch, apply_x_filter);
			stage_memory_x.reset();
			// 2. 对每个磁盘 parser 执行 X -> LCA。
			std::unique_ptr<QueryStageTimer> stage_disk_x;
			if (g_query_stage_profile) stage_disk_x = std::make_unique<QueryStageTimer>("disk_x_to_lca");
			for (size_t i = 0; i < disk_x_results.size(); ++i) {
				auto new_disk_lca_result = DiskLcaResult(
					disk_x_results[i].sync_candidates, disk_x_results[i].parsers);
				new_disk_lca_result.file_metadata = disk_x_results[i].file_metadata;
				for (size_t j = 0; j < disk_x_results[i].parsers.size(); ++j) {
					auto parser = disk_x_results[i].parsers[j];
					new_disk_lca_result.bitmap_lca[j] = parser->filter_columnar_data_by_bitmap_from_x_to_lca(
						field_id_x, field_id_lca, disk_x_results[i].bitmap_xy[j],
						filter_x, read_epoch, apply_x_filter);
					parser->get_to_root_mask_for_field_id(
						field_id_lca, new_disk_lca_result.bitmap_lca_to_root[j]);
					ensure_lca_boundary_index(
						disk_x_results[i].file_metadata.size() > j ? disk_x_results[i].file_metadata[j] : nullptr,
						*parser, field_id_lca, &new_disk_lca_result.bitmap_lca_to_root[j]);
					if (g_query_stage_profile)
						g_query_stage_profile->add_counter("disk_x_to_lca_calls", 1);
				}
				disk_lca_results.push_back(std::move(new_disk_lca_result));
			}
			stage_disk_x.reset();
			// 3. 对内存和磁盘的过滤结果进行跨层互通。
			if (sync_layers) {
				QueryStageTimer stage("sync_layers");
				sync_multi_layer_doc_ids(collection, field_id_lca, *memory_lca_node_info, disk_lca_results, read_epoch);
			}
			if (memo_eligible) {
				auto cached = std::make_shared<CachedLcaProjection>();
				cached->lca_field_id = field_id_lca;
				cached->memory = std::make_shared<const MemoryLcaNodeInfo>(*memory_lca_node_info);
				cached->disk = std::make_shared<const std::vector<DiskLcaResult>>(disk_lca_results);
				context->lca_memo[memo_key] = std::move(cached);
				if (g_query_stage_profile)
					g_query_stage_profile->add_counter("projection_memo_stores", 1);
			}
		}
		// 4. 对内存互通完的memory_lca_node_info通过get_memory_xy_node_info_from_memory_lca_node_info得到memory_xy_node_info
		std::shared_ptr<MemoryXYNodeInfo> new_memory_xy_node_info;
		{
			QueryStageTimer stage_memory_y("memory_lca_to_y");
			new_memory_xy_node_info = get_memory_xy_node_info_from_memory_lca_node_info(
				collection, *memory_lca_node_info, field_id_y, field_id_lca);
		}
		// 5. 对磁盘层互通完的DiskLcaResult通过parser.filter_columnar_data_by_bitmap_from_lca_to_y得到DiskXYResult（会通过bitmap_lca进行生成对应的bitmap_y(不包括null，未进行属性y上的过滤)）
		// 这里直接复用std::vector<DiskXYResult>& disk_x_results，只需要改其中的bitmap_xy即可
		QueryStageTimer stage_disk_y("disk_lca_to_y");
		for (size_t i = 0; i < disk_lca_results.size(); ++i) {
			for (size_t j = 0; j < disk_lca_results[i].parsers.size(); ++j) {
				auto parser = disk_lca_results[i].parsers[j];
				// disk_x_results[i].bitmap_xy[j].clear(); 不需要手动clear(),filter_columnar_data_by_bitmap_from_lca_to_y中是std::move(bitmap_lca)
				// If Y is the LCA itself, the synchronized LCA bitmap is already
				// the target bitmap. Several matching children under one parent
				// therefore contribute one parent bit.
				if (field_id_lca == field_id_y) {
					disk_x_results[i].bitmap_xy[j] = std::move(disk_lca_results[i].bitmap_lca[j]);
				} else {
					disk_x_results[i].bitmap_xy[j] = parser->filter_columnar_data_by_bitmap_from_lca_to_y(
						field_id_lca, field_id_y, disk_lca_results[i].bitmap_lca[j]);
				}
				if (g_query_stage_profile)
					g_query_stage_profile->add_counter("disk_lca_to_y_calls", 1);
			}
		}
		// Optional per-SSTable diagnostics for large-data bitmap debugging.  Keep
		// this entirely out of the normal path: it only runs when explicitly
		// requested and reports the compact bitmap population after each stage.
		if (std::getenv("BLEND_DEBUG_Q01_PER_SSTABLE")) {
			auto popcount_bitmap = [](const std::vector<uint64_t>& bm) {
				size_t n = 0;
				for (uint64_t w : bm) n += static_cast<size_t>(__builtin_popcountll(w));
				return n;
			};
			for (size_t i = 0; i < disk_x_results.size(); ++i) {
				for (size_t j = 0; j < disk_x_results[i].parsers.size(); ++j) {
					auto p = disk_x_results[i].parsers[j];
					if (!p) continue;
					std::cerr << "[q01-sstable] x=" << field_id_x
						<< " lca=" << field_id_lca << " y=" << field_id_y
						<< " level=" << i << " file=" << j
						<< " range=" << (disk_x_results[i].file_metadata.size() > j && disk_x_results[i].file_metadata[j]
							? std::to_string(disk_x_results[i].file_metadata[j]->doc_id_b) + "-" +
							  std::to_string(disk_x_results[i].file_metadata[j]->doc_id_e) : "?")
						<< " docs=" << p->getDocCount()
						<< " xbits=" << popcount_bitmap(
							disk_x_results[i].bitmap_xy[j])
						<< " lca_bits=" << popcount_bitmap(
							disk_lca_results[i].bitmap_lca[j])
						<< " ybits=" << popcount_bitmap(
							disk_x_results[i].bitmap_xy[j]);
					if (field_id_y == 70 || field_id_y == 71) {
						DocumentSSTableParser::BitmapAggregateResult a;
						if (field_id_y == 71)
							a = p->aggregate_columnar_bitmap<double>(field_id_y,
								disk_x_results[i].bitmap_xy[j], read_epoch);
						else
							a = p->aggregate_columnar_bitmap<int64_t>(field_id_y,
								disk_x_results[i].bitmap_xy[j], read_epoch);
						std::cerr << " values=" << a.count << ":" << std::setprecision(17)
							<< a.sum << std::setprecision(6);
					}
					std::cerr << "\n";
				}
			}
		}
		return std::make_pair(std::move(*new_memory_xy_node_info), std::move(disk_x_results));
	}

	std::shared_ptr<const SstableLcaBoundaryIndex> Transaction::ensure_lca_boundary_index(
		FileMetaData* metadata, DocumentSSTableParser& parser, field_type_t lca_field_id,
		const std::vector<uint64_t>* boundary_mask)
	{
		const size_t n_lca = lca_field_id == CollectionSchema::ROOT_LCA
			? parser.getDocCount() : parser.getFieldTypeIncludeNullCount(lca_field_id);
		const size_t doc_count = parser.getDocCount();
		auto valid_index = [&](const std::shared_ptr<const SstableLcaBoundaryIndex>& index) {
			return index && index->n_lca == n_lca &&
				index->doc_start.size() == doc_count && index->doc_len.size() == doc_count;
		};
		// Fast lookup uses a short lock. If the boundary mask itself is not
		// supplied, prepare it outside the lock because parser mask lookup may
		// acquire the same mutex and may read the SSTable on its own cache miss.
		if (metadata) {
			std::lock_guard<std::mutex> metadata_lock(metadata->query_index_mutex);
			if (metadata->query_index) {
				auto it = metadata->query_index->lca_boundaries.find(lca_field_id);
				if (it != metadata->query_index->lca_boundaries.end() && valid_index(it->second)) {
					if (g_query_stage_profile)
						g_query_stage_profile->add_counter("lca_boundary_cache_hits", 1);
					return it->second;
				}
			}
			if (g_query_stage_profile)
				g_query_stage_profile->add_counter("lca_boundary_cache_misses", 1);
		}
		std::vector<uint64_t> derived_mask;
		if (!boundary_mask) {
			parser.get_to_root_mask_for_field_id(lca_field_id, derived_mask);
			boundary_mask = &derived_mask;
		}

		// Serialize only the pure in-memory boundary scan. A second lookup after
		// mask preparation guarantees that exactly one equivalent index is built
		// and published for a file/LCA pair under concurrent Transactions.
		std::unique_lock<std::mutex> build_lock;
		if (metadata) {
			build_lock = std::unique_lock<std::mutex>(metadata->query_index_mutex);
			if (!metadata->query_index)
				metadata->query_index = std::make_shared<SstableQueryIndex>();
			auto it = metadata->query_index->lca_boundaries.find(lca_field_id);
			if (it != metadata->query_index->lca_boundaries.end() && valid_index(it->second)) {
				if (g_query_stage_profile)
					g_query_stage_profile->add_counter("lca_boundary_cache_hits", 1);
				return it->second;
			}
		}
		if (n_lca == 0 || doc_count == 0) {
			auto empty = std::make_shared<SstableLcaBoundaryIndex>();
			empty->n_lca = n_lca;
			empty->doc_start.resize(doc_count, 0);
			empty->doc_len.resize(doc_count, 0);
			if (metadata) {
				metadata->query_index->lca_boundaries[lca_field_id] = empty;
			}
			return empty;
		}
		std::vector<size_t> boundaries;
		boundaries.push_back(0);
		if (boundary_mask) {
			const size_t zero_offset = (64 - (n_lca % 64)) % 64;
			for (size_t i = 0; i < n_lca; ++i) {
				const size_t bit_index = zero_offset + i;
				const size_t word = bit_index / 64;
				const size_t bit = 63 - (bit_index % 64);
				if (word < boundary_mask->size() && (((*boundary_mask)[word] >> bit) & 1ULL))
					boundaries.push_back(i + 1);
			}
		}
		if (boundaries.size() != doc_count + 1) {
			throw std::runtime_error("invalid LCA boundary mask: expected " +
				std::to_string(doc_count) + " docs, got " +
				std::to_string(boundaries.size() - 1));
		}
		auto built = std::make_shared<SstableLcaBoundaryIndex>();
		built->n_lca = n_lca;
		built->doc_start.resize(doc_count);
		built->doc_len.resize(doc_count);
		for (size_t i = 0; i < doc_count; ++i) {
			built->doc_start[i] = static_cast<uint32_t>(boundaries[i]);
			built->doc_len[i] = static_cast<uint32_t>(boundaries[i + 1] - boundaries[i]);
		}
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("lca_boundary_builds", 1);
			g_query_stage_profile->add_counter("lca_boundary_bytes", static_cast<uint64_t>(
				built->doc_start.size() * sizeof(uint32_t) + built->doc_len.size() * sizeof(uint32_t)));
		}
		if (!metadata) return built;
		metadata->query_index->lca_boundaries[lca_field_id] = built;
		return built;
	}
	// 在内存中将进行x->lca这一步过滤，即先对MemoryXYNodeInfo中的属性x进行过滤筛选，然后通过MemoryXYNodeInfo获得MemoryLcaNodeInfo
	template<typename T>
	std::shared_ptr<MemoryLcaNodeInfo> Transaction::get_memory_lca_node_info_from_memory_xy_node_info(Collection* collection, MemoryXYNodeInfo& memory_xy_node_info, field_type_t field_id_xy, field_type_t field_id_lca, ValueFilter<T>& value_filter, time_t time, bool apply_x_filter)
	{
		auto memory_lca_node_info = std::make_shared<MemoryLcaNodeInfo>();
		memory_lca_node_info->doc_ids[0] = memory_xy_node_info.doc_ids[0];
		memory_lca_node_info->doc_ids[1] = memory_xy_node_info.doc_ids[1];
		memory_lca_node_info->shard_keepalive = memory_xy_node_info.shard_keepalive;
		memory_lca_node_info->sync_candidates = memory_xy_node_info.sync_candidates;
		// 透传每个 doc 所在的内存 shard（active 或 pending），供后续 lca->y 阶段复用。
		memory_lca_node_info->doc_shards[0] = memory_xy_node_info.doc_shards[0];
		memory_lca_node_info->doc_shards[1] = memory_xy_node_info.doc_shards[1];
		if (field_id_lca == CollectionSchema::ROOT_LCA) {
			size_t begin = 0;
			for (size_t i = 0; i < memory_xy_node_info.doc_ids[0].size(); ++i) {
				const size_t end = memory_xy_node_info.xy_index_ranges[0][i];
				bool selected = false;
				DocumentShard* shard = memory_xy_node_info.doc_shards[0][i];
				if (shard) {
					std::shared_lock<wp_shared_mutex> lk(shard->mutex);
					const idx_t pool = memory_xy_node_info.doc_ids[0][i].second;
					if (pool < shard->doc_pool.size()) {
						const auto& entry = shard->doc_pool[pool];
						for (size_t j = begin; j < end && !selected; ++j) {
							const uint16_t node = memory_xy_node_info.xy_index_in_json_field_pool[j];
							if (node >= entry.json_field_pool.size()) continue;
							const auto& point = entry.json_field_pool[node];
							if (point.end == NULL_LEAF_END) continue;
							if (!apply_x_filter) { selected = true; continue; }
							try {
								selected = value_filter.is_filter(string_to_value<T>(
									entry.read_leaf_value(point)));
							} catch (...) { selected = false; }
						}
					}
				}
				if (selected)
					memory_lca_node_info->lca_index_in_json_field_pool.push_back({0, true});
				memory_lca_node_info->lca_index_ranges[0].push_back(
					memory_lca_node_info->lca_index_in_json_field_pool.size());
				begin = end;
			}
			return memory_lca_node_info;
		}
		// 所有内存 shard（active + pending immutable）的 doc 均归并在 slot[0]，
		// 每个 doc 的实际 shard 由 memory_xy_node_info.doc_shards[shard_index][i] 指定。
		for (size_t shard_index = 0; shard_index < 1; shard_index++) {
			size_t begin = 0;
			for (size_t i = 0; i < memory_xy_node_info.doc_ids[shard_index].size(); i++) {
				size_t end = memory_xy_node_info.xy_index_ranges[shard_index][i];
				auto doc_index = memory_xy_node_info.doc_ids[shard_index][i].second;
				auto* shard = memory_xy_node_info.doc_shards[shard_index][i];
				// P1-C: 读 doc_pool 须持 shard 读锁，与 add_document 的 push_back
				// (ConcurrentArray 扩容) 互斥。此前无锁读曾与并发写竞争，损坏数据并
				// 使 shard->mutex (wp_shared_mutex) 的 __readers 计数错乱，写者
				// (loader 的 add_document unique_lock) 永久阻塞，表现为整体死锁。
				if (!shard) {
					memory_lca_node_info->lca_index_ranges[shard_index].push_back(
						memory_lca_node_info->lca_index_in_json_field_pool.size());
					begin = end;
					continue;
				}
				// DocumentEntry is owned by the shard's ConcurrentArray.  Keep the
				// shard lock for the complete traversal so a concurrent append cannot
				// race with the bounds check or leave a borrowed entry reference live.
				std::shared_lock<wp_shared_mutex> lk(shard->mutex);
				if (doc_index < shard->doc_pool.size()) {
					const DocumentEntry& entry = shard->doc_pool[doc_index];
					if (!entry.deleted) {
					// 记录“通过 x 过滤”的 LCA 节点本身（json_field_pool 下标）。
					// 注意不能用 LCA 的对齐 pk 当键：pk 只在父实例内唯一
					// （O1/L1 与 O2/L1 的 pk 都是 0），按 pk 回查会把兄弟父实例的元素
					// 一并置位。节点下标是 doc 内唯一的。
					std::unordered_set<uint16_t> lca_hit_nodes;
					for (size_t j = begin; j < end; j++) {
						auto x_index = memory_xy_node_info.xy_index_in_json_field_pool[j];
						auto begin_idx = entry.json_field_pool[x_index].begin;
						auto end_idx = entry.json_field_pool[x_index].end;
						if (end_idx == (uint16_t)-1) {
							// 如果是null节点，直接跳过（引用型位置 -2 是有效值，交由读取解析）
							continue;
						}
						if (apply_x_filter) {
							auto x_value_string = entry.read_leaf_value(entry.json_field_pool[x_index]);
							T x_value = string_to_value<T>(x_value_string);
							if (!value_filter.is_filter(x_value)) continue;
						}
						// 通过x_index向lca遍历得到lca_index
						auto pre = entry.pre[x_index];
						while (pre < entry.json_field_pool.size() &&
							   entry.json_field_pool[pre].field_type_index != field_id_lca) {
							pre = entry.pre[pre];
						}
						if (pre >= entry.json_field_pool.size()) {
							// 未找到 lca 祖先（理论上不会发生），跳过
							continue;
						}
						// lca 一定是非叶子节点：记录节点下标，避免局部 pk 冲突。
						lca_hit_nodes.insert(pre);
					}
					for (size_t j = 0; j < entry.positions_by_field_id[field_id_lca].size(); j++) {
						auto lca_index = entry.positions_by_field_id[field_id_lca][j];
						memory_lca_node_info->lca_index_in_json_field_pool.push_back(
							std::make_pair(lca_index, lca_hit_nodes.count(lca_index) > 0));
					}
				}
				}
				memory_lca_node_info->lca_index_ranges[shard_index].push_back(memory_lca_node_info->lca_index_in_json_field_pool.size());
				begin = end;
			}
		}
		return memory_lca_node_info;
	}
	// 在内存中将进行lca->y这一步过滤，即通过MemoryLcaNodeInfo获得MemoryXYNodeInfo
	std::shared_ptr<MemoryXYNodeInfo> Transaction::get_memory_xy_node_info_from_memory_lca_node_info(Collection* collection, MemoryLcaNodeInfo& memory_lca_node_info, field_type_t field_id_xy, field_type_t field_id_lca)
	{
		auto memory_xy_node_info = std::make_shared<MemoryXYNodeInfo>();
		memory_xy_node_info->doc_ids[0] = memory_lca_node_info.doc_ids[0];
		memory_xy_node_info->doc_ids[1] = memory_lca_node_info.doc_ids[1];
		memory_xy_node_info->shard_keepalive = memory_lca_node_info.shard_keepalive;
		memory_xy_node_info->sync_candidates = memory_lca_node_info.sync_candidates;
		// 透传每个 doc 所在的内存 shard（active 或 pending）。
		memory_xy_node_info->doc_shards[0] = memory_lca_node_info.doc_shards[0];
		memory_xy_node_info->doc_shards[1] = memory_lca_node_info.doc_shards[1];
		if (field_id_lca == CollectionSchema::ROOT_LCA) {
			size_t begin = 0;
			for (size_t i = 0; i < memory_lca_node_info.doc_ids[0].size(); ++i) {
				const size_t end = memory_lca_node_info.lca_index_ranges[0][i];
				bool selected = false;
				for (size_t j = begin; j < end; ++j)
					if (memory_lca_node_info.lca_index_in_json_field_pool[j].second) {
						selected = true;
						break;
					}
				if (selected) {
					DocumentShard* shard = memory_lca_node_info.doc_shards[0][i];
					if (shard) {
						std::shared_lock<wp_shared_mutex> lk(shard->mutex);
						const idx_t pool = memory_lca_node_info.doc_ids[0][i].second;
						if (pool < shard->doc_pool.size()) {
							const auto& entry = shard->doc_pool[pool];
							if (field_id_xy < entry.positions_by_field_id.size())
								for (size_t node : entry.positions_by_field_id[field_id_xy])
									memory_xy_node_info->xy_index_in_json_field_pool.push_back(
										static_cast<uint16_t>(node));
						}
					}
				}
				memory_xy_node_info->xy_index_ranges[0].push_back(
					memory_xy_node_info->xy_index_in_json_field_pool.size());
				begin = end;
			}
			return memory_xy_node_info;
		}
		auto path = collection->schema->get_path_from_lca_to_x(field_id_lca, field_id_xy);
		// 所有内存 shard（active + pending immutable）的 doc 均归并在 slot[0]，
		// 每个 doc 的实际 shard 由 memory_lca_node_info.doc_shards[shard_index][i] 指定。
		for (size_t shard_index = 0; shard_index < 1; shard_index++) {
			size_t n_docs = memory_lca_node_info.doc_ids[shard_index].size();
		// 批量按 shard 加锁：锁内仅快照 entry 指针，拷贝（含大 content 字符串）放到锁外。
		// ConcurrentArray 桶式分配保证已 push_back 的元素地址不变，DocumentEntry 在
		// push_back 后不可变（add/delete 均 push 新条目），故锁外按指针拷贝是安全的；
		// 这样把可能耗时数百毫秒的整批拷贝移出读临界区，避免长时间持读锁饿死写者。
	std::vector<const DocumentEntry*> entry_ptrs(n_docs, nullptr);
	{
		std::unordered_map<DocumentShard*, std::vector<std::pair<size_t, idx_t>>> shard_groups;
		for (size_t i = 0; i < n_docs; i++) {
			auto doc_index = memory_lca_node_info.doc_ids[shard_index][i].second;
			auto* shard = memory_lca_node_info.doc_shards[shard_index][i];
			shard_groups[shard].push_back({i, doc_index});
		}
		for (auto& [shard, docs] : shard_groups) {
			std::shared_lock<wp_shared_mutex> lk(shard->mutex);
			for (auto& [i, doc_index] : docs)
				if (doc_index < shard->doc_pool.size())
					entry_ptrs[i] = &shard->doc_pool[doc_index];
		}
	}
		size_t begin = 0;
		size_t end = begin;
		for (size_t i = 0; i < n_docs; i++) {
			end = memory_lca_node_info.lca_index_ranges[shard_index][i];
			const DocumentEntry* entry_ptr = entry_ptrs[i];
			if (entry_ptr && !entry_ptr->deleted) {
				const DocumentEntry& entry = *entry_ptr;
					for (size_t j = begin; j < end; j++) {
						if(!memory_lca_node_info.lca_index_in_json_field_pool[j].second) {
							continue;
						}
						auto lca_index = memory_lca_node_info.lca_index_in_json_field_pool[j].first;
						if (field_id_xy == field_id_lca) {
							// Degenerate LCA==Y projection: preserve the selected LCA
							// node directly. x->lca already folded child hits by parent.
							memory_xy_node_info->xy_index_in_json_field_pool.push_back(lca_index);
							continue;
						}
						// 从lca_index按照path的顺序往下遍历找到所有的y_index
						std::vector<uint16_t> father_indexes;
						std::vector<uint16_t> child_indexs;
						father_indexes.push_back(lca_index);
						for (size_t k = 1; k < path.size(); k++) {
							for (size_t father_index : father_indexes) {
								for (size_t child_index : entry.json_tree[father_index]) {
									if(entry.json_field_pool[child_index].field_type_index == path[k]) {
										if (k == path.size() - 1) {
											memory_xy_node_info->xy_index_in_json_field_pool.push_back(child_index);
										} else {
											child_indexs.push_back(child_index);
										}
									}
								}
							}
							father_indexes = child_indexs;
							child_indexs.clear();
						}
					}
				}
				memory_xy_node_info->xy_index_ranges[shard_index].push_back(memory_xy_node_info->xy_index_in_json_field_pool.size());
				begin = end;
			}
		}
		return memory_xy_node_info;
	}
	// bitmap 位读写辅助：采用右对齐 MSB 优先约定（与 get_kth_mask_for_field_id / bitmap_pext 一致）：
	// 共 ceil(n/64) 个 uint64，前 zero_off=(64-n%64)%64 位为填充 0，随后 n 个有效位按 MSB 优先排列，
	// 第 i 个出现(occurrence, 0-based) 位于全局 MSB 序号 (zero_off + i)。
	static inline int sync_get_bit(const std::vector<uint64_t>& bm, size_t n, size_t i) {
		size_t zero_off = (64 - (n % 64)) % 64;
		size_t idx = zero_off + i;
		size_t g = idx / 64, b = 63 - (idx % 64);
		if (g >= bm.size()) return 0;
		return (int)((bm[g] >> b) & 1ULL);
	}
	static inline void sync_set_bit(std::vector<uint64_t>& bm, size_t n, size_t i, int v) {
		size_t zero_off = (64 - (n % 64)) % 64;
		size_t idx = zero_off + i;
		size_t g = idx / 64, b = 63 - (idx % 64);
		if (g >= bm.size()) return;
		if (v) bm[g] |= (1ULL << b);
		else   bm[g] &= ~(1ULL << b);
	}
	// Query layouts retain doc IDs in physical SSTable order.  Reuse that stable
	// order in collectors/aggregates instead of creating a second parser merely
	// to scan getNextDocMsg() again.
	static bool parser_doc_range(const DiskXYResult& result, size_t parser_index,
		size_t expected_docs, size_t& begin, size_t& end)
	{
		if (!result.doc_ids || !result.parser_ids) return false;
		begin = 0;
		for (const auto& [index, range_end] : *result.parser_ids) {
			if (range_end < begin || range_end > result.doc_ids->size()) return false;
			if (index == parser_index) {
				end = range_end;
				return end - begin == expected_docs;
			}
			begin = range_end;
		}
		return false;
	}
	// 生成一个「全 1」的紧凑右对齐 MSB 优先位图，有效位数为 n（前导 zero_off 位为 0 填充）。
	static inline std::vector<uint64_t> make_all_ones_bitmap(size_t n) {
		std::vector<uint64_t> bm((n + 63) / 64, 0);
		size_t zero_off = (64 - (n % 64)) % 64;
		for (size_t i = 0; i < n; i++) {
			size_t idx = zero_off + i;
			bm[idx / 64] |= (1ULL << (63 - (idx % 64)));
		}
		return bm;
	}
	// ==================== LCA 元素逻辑身份（pk 路径） ====================
	// 逻辑身份 = 从文档根到该非叶子节点的「对齐 pk 路径」。更新路径保证已有元素复用
	// 原 pk、新元素在父实例内追加到末尾，因此同一逻辑元素的 pk 路径跨版本稳定；而
	// doc 内的出现位置会因向较早父实例追加而整体错位，不能直接按位置 OR / 并集。
	static void append_pk_key_component(std::string& key, uint32_t pk) {
		key.append(reinterpret_cast<const char*>(&pk), sizeof(uint32_t));
	}

	// 内存版本：为某个 doc 的 LCA 出现序（lca_index_in_json_field_pool 的本地区间）
	// 生成 pk 路径 → 本地下标。返回 false 表示结构异常或身份不唯一，调用方退回旧路径。
	static bool build_memory_lca_keymap(const DocumentEntry* entry,
		const std::pair<uint16_t, bool>* items, size_t len,
		std::unordered_map<std::string, uint32_t>& out)
	{
		out.clear();
		if (!entry) return false;
		out.reserve(len * 2);
		std::vector<uint32_t> pks;
		std::string key;
		for (size_t i = 0; i < len; ++i) {
			uint16_t node = items[i].first;
			if (node >= entry->json_field_pool.size()) return false;
			pks.clear();
			uint16_t cur = node;
			while (true) {
				pks.push_back(entry->json_field_pool[cur].begin);
				if (cur == 0 || cur >= entry->pre.size()) break;
				uint16_t parent = entry->pre[cur];
				if (parent == cur || parent >= entry->json_field_pool.size()) break;
				cur = parent;
			}
			key.clear();
			for (size_t d = 0; d < pks.size(); ++d)
				append_pk_key_component(key, pks[pks.size() - 1 - d]);
			if (!out.emplace(std::move(key), static_cast<uint32_t>(i)).second) return false;
		}
		return true;
	}

	// 磁盘 SSTable：读取某个 doc 的三元组子树，按前序 DFS 为 LCA 字段的每个出现
	// 位置生成 pk 路径 → 本地下标。三元组顺序与列存出现序一致，因此本地下标可直接
	// 用作该来源 bitmap_lca 的位下标。
	struct DiskLcaKeymapBuilder {
		static constexpr size_t TRIPLE_SIZE =
			sizeof(tree_structure_t) + sizeof(field_type_t) +
			sizeof(field_value_pos_in_columnar_data_t);
		const char* raw = nullptr;
		size_t node_count = 0;
		field_type_t lca_field = 0;
		std::unordered_map<std::string, uint32_t>* out = nullptr;
		std::string key;
		uint32_t local = 0;
		bool duplicate = false;

		size_t visit(size_t idx) {
			const char* p = raw + idx * TRIPLE_SIZE;
			tree_structure_t dfs = util::GetDecodeFixed<tree_structure_t>(p);
			p += sizeof(tree_structure_t);
			field_type_t fid = util::GetDecodeFixed<field_type_t>(p);
			p += sizeof(field_type_t);
			field_value_pos_in_columnar_data_t second =
				util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(p);
			if (dfs == 0) return idx + 1; // 叶子不参与 LCA 身份
			const size_t saved = key.size();
			append_pk_key_component(key, static_cast<uint32_t>(second));
			if (fid == lca_field) {
				if (!out->emplace(key, local).second) duplicate = true;
				++local;
			}
			size_t child = idx + 1;
			for (tree_structure_t c = 0; c < dfs && child < node_count; ++c)
				child = visit(child);
			key.resize(saved);
			return child;
		}
	};

	static bool build_disk_lca_keymap(DocumentSSTableParser* parser, doc_id_t doc_id,
		field_type_t lca_field, size_t expected_len,
		std::unordered_map<std::string, uint32_t>& out)
	{
		out.clear();
		if (!parser) return false;
		FileReader* reader = parser->getReader();
		if (!reader) return false;
		auto range = parser->getDocOffset(doc_id);
		if (range.first == std::numeric_limits<doc_offset_t>::max()) return false;
		if (range.second < range.first) return false;
		const size_t count = static_cast<size_t>(range.second - range.first);
		if (count == 0) return expected_len == 0;
		std::string raw;
		raw.resize(count * DiskLcaKeymapBuilder::TRIPLE_SIZE);
		if (!reader->fread(raw.data(), raw.size(),
			static_cast<size_t>(range.first) * DiskLcaKeymapBuilder::TRIPLE_SIZE)) return false;
		DiskLcaKeymapBuilder builder;
		builder.raw = raw.data();
		builder.node_count = count;
		builder.lca_field = lca_field;
		builder.out = &out;
		builder.visit(0);
		return !builder.duplicate && out.size() == expected_len;
	}
	// ==================== sync_multi_layer_doc_ids 多层互通（k 路归并版）====================
	// 目标：把同一个 doc_id 在多路（内存更新版 + 磁盘各层基线版）上的 lca 过滤结果做并集(OR)，
	// 再写回各路，使得后续 lca->y 过滤时每一路都持有合并后的结果。
	//
	// 关键性质（源自 insert/update 的实现）：update 维护全量树结构，已有元素复用旧
	// 对齐 pk、新元素在父实例内追加（pk = group_max+1），因此「逻辑身份」= 从文档根到
	// 该元素的 pk 路径，跨版本稳定。但 doc 内的展开位置不稳定：旧 [O1/L1, O2/L1] 向
	// O1 追加 L2 后变为 [O1/L1, O1/L2, O2/L1]，旧 O2/L1 的 doc 内下标 1 → 2。此时
	// 按位置左对齐会把 O2/L1 与 O1/L2 互写，因此这里按 pk 路径配对后再 OR：
	//   内存 0:1 0:2 1:0 与 L0 0:1 1:0 → 0:1、1:0 互通，0:2 只存在于新版本。
	// 只有当无法建立 pk 路径身份（LCA 为叶子、结构缺失、pk 路径重复）时才退回按位置
	// 左对齐的旧路径，并且该旧路径仅在两个版本的元素序互为前缀时成立。
	//
	// 做法：把「内存」与「每个磁盘层」都抽象成一条按 doc_id 升序排列的位段流（内存流排序一次，
	// 磁盘候选按 parser 定位后再排序，以覆盖 L0 文件区间重叠），对这些流做 k 路归并；当某 doc_id
	// 同时命中 >=2 条流时，按逻辑身份 OR 后写回（比特只会 0->1，故无需清零）。每个来源的
	// 本地 LCA 出现下标 → 规范来源（最新可见版本）下标的映射同时缓存，供 QueryElements 使用。
	//
	// 定位磁盘某 doc 的位段：bitmap_lca 以 lca 节点为粒度、右对齐 MSB 优先存储，覆盖文件内全部 doc。
	// 按该 doc 的 k=1 文档边界 mask 得到 [start, start+count)；逻辑身份则读取该 doc 的三元组子树
	// 做一次前序 DFS（build_disk_lca_keymap），仅对跨层候选 doc 执行。
	void Transaction::sync_multi_layer_doc_ids(Collection* collection, field_type_t lca_field_id,
		MemoryLcaNodeInfo& memory_lca_node_info, std::vector<DiskLcaResult>& disk_results, time_t read_epoch)
	{
		const auto& sync_candidates = memory_lca_node_info.sync_candidates;
		if (!sync_candidates || sync_candidates->empty()) return;

		// 统一的「某 doc 在某一路上的 lca 结果位段」视图（左对齐：第 0 位是该 doc 的首个 lca 节点）。
		struct LcaSeg {
			doc_id_t doc_id = 0;
			size_t len = 0;
			bool is_mem = false;
			// 内存路：直接指向 lca_index_in_json_field_pool 中该 doc 的首个 lca 槽（连续 len 个）。
			std::pair<uint16_t, bool>* mem_ptr = nullptr;
			// 内存路：对应版本的 entry（用于按 pk 路径建立逻辑身份）。
			const DocumentEntry* mem_entry = nullptr;
			// 磁盘路：指向某 parser 的 bitmap_lca（右对齐 MSB），disk_n 为对齐位长，起点 disk_start。
			std::vector<uint64_t>* disk_bm = nullptr;
			size_t disk_n = 0;
			size_t disk_start = 0;
			DocumentSSTableParser* parser = nullptr;
			int64_t disk_level = 0;
			int64_t disk_file_id = 0;
			int get(size_t k) const {
				if (k >= len) return 0;
				return is_mem ? (mem_ptr[k].second ? 1 : 0)
				              : sync_get_bit(*disk_bm, disk_n, disk_start + k);
			}
			void set_one(size_t k) { // 仅置 1（OR 合并只会把比特从 0 抬到 1）
				if (k >= len) return;
				if (is_mem) mem_ptr[k].second = true;
				else sync_set_bit(*disk_bm, disk_n, disk_start + k, 1);
			}
			void set(size_t k, int v) { // 置 0 或 1：新版来源的过滤结果覆盖旧来源
				if (k >= len) return;
				if (is_mem) mem_ptr[k].second = (v != 0);
				else sync_set_bit(*disk_bm, disk_n, disk_start + k, v);
			}
		};
		// streams[0] = 内存路；streams[1..] = 各磁盘层。每条流内按 doc_id 升序。
		std::vector<std::vector<LcaSeg>> streams(1 + disk_results.size());
		// ---- 1. 构造内存流 ----
		{
			QueryStageTimer stage("sync_memory_stream");
			auto& mem = streams[0];
			auto& pool = memory_lca_node_info.lca_index_in_json_field_pool;
			for (int shard = 0; shard < 2; shard++) {
				auto& dids = memory_lca_node_info.doc_ids[shard];
				auto& ranges = memory_lca_node_info.lca_index_ranges[shard];
				size_t begin = 0;
				for (size_t i = 0; i < dids.size() && i < ranges.size(); i++) {
					size_t end = ranges[i];
					if (end > begin && sync_candidates->find(dids[i].first) != sync_candidates->end()) {
						LcaSeg s;
						s.doc_id = dids[i].first;
						s.is_mem = true;
						s.mem_ptr = &pool[begin];
						s.len = end - begin;
						if (shard < 2 && i < memory_lca_node_info.doc_shards[shard].size()) {
							DocumentShard* doc_shard = memory_lca_node_info.doc_shards[shard][i];
							if (doc_shard) {
								std::shared_lock<wp_shared_mutex> lk(doc_shard->mutex);
								const idx_t pool_index = dids[i].second;
								if (pool_index < doc_shard->doc_pool.size())
									s.mem_entry = &doc_shard->doc_pool[pool_index];
							}
						}
						mem.push_back(s);
					}
					begin = end;
				}
			}
			// 两个 shard 拼接后可能非全局有序，排序以保证归并前提。
			std::sort(mem.begin(), mem.end(),
				[](const LcaSeg& a, const LcaSeg& b) { return a.doc_id < b.doc_id; });
		}
		// ---- 2. 构造各磁盘层流 ----
		{
		QueryStageTimer stage_disk_stream("sync_disk_stream");
		for (size_t r = 0; r < disk_results.size(); r++) {
			auto& R = disk_results[r];
			if (!R.sync_candidates.parser_ids || !R.sync_candidates.doc_ids) continue;
			auto& pids = *R.sync_candidates.parser_ids;
			auto& dids = *R.sync_candidates.doc_ids;
			if (dids.empty()) continue;
			// 2a. 每个 parser：只为真正进入 sync_candidates.doc_ids 的候选 doc
			// 定位 LCA 位段。候选已在上游按 memory/磁盘来源归并筛成重合
			// 候选，因此非重合 doc 不应触发区间物化。
			// 改造：用已加载的 lca_to_root level mask（bitmap_lca_to_root[j]）扫描 doc 边界，
			// 替代原来读树结构逐三元组数 lca 的慢路径。mask 的 1 位标记每个 doc 的首个 lca
			// 节点位置（run-start 编码），末尾哨兵 1 标记最后 doc 的结束边界。
			struct ParserPrefix {
				std::unordered_map<size_t, size_t> start;
				std::unordered_map<size_t, size_t> count;
				size_t n_lca = 0;
			};
			std::vector<ParserPrefix> prefix(R.parsers.size());
			size_t pi = 0;
			std::vector<std::vector<size_t>> wanted_by_parser(R.parsers.size());
			for (size_t p = 0; p < dids.size(); ++p) {
				while (pi < pids.size() && p >= pids[pi].second) ++pi;
				if (pi >= pids.size()) break;
				size_t parser_id = pids[pi].first;
				if (parser_id < wanted_by_parser.size())
					wanted_by_parser[parser_id].push_back(dids[p].second);
			}
			for (size_t j = 0; j < R.parsers.size(); j++) {
				auto& pf = prefix[j];
				auto& wanted = wanted_by_parser[j];
				if (wanted.empty()) continue;
				pf.start.reserve(wanted.size());
				pf.count.reserve(wanted.size());
				size_t n_lca = lca_field_id == CollectionSchema::ROOT_LCA
					? R.parsers[j]->getDocCount()
					: R.parsers[j]->getFieldTypeIncludeNullCount(lca_field_id);
				size_t doc_count = R.parsers[j]->getDocCount();
				if (n_lca == 0) {
					pf.n_lca = 0;
					continue;
				}
				FileMetaData* metadata = (j < R.file_metadata.size()) ? R.file_metadata[j] : nullptr;
				auto cached_index = ensure_lca_boundary_index(
					metadata, *R.parsers[j], lca_field_id, &R.bitmap_lca_to_root[j]);
				for (size_t k : wanted) {
					if (k < cached_index->doc_start.size()) {
						pf.start.emplace(k, cached_index->doc_start[k]);
						pf.count.emplace(k, cached_index->doc_len[k]);
					}
				}
				pf.n_lca = n_lca;
				}
			// 2b. 候选 doc_ids 映射到 parser 位段，构造并排序该层流。
			auto& out = streams[1 + r];
			pi = 0; // parser_ids 游标
			for (size_t p = 0; p < dids.size(); p++) {
				while (pi < pids.size() && p >= pids[pi].second) pi++;
				if (pi >= pids.size()) break;
				size_t j = pids[pi].first;
				size_t idx = dids[p].second; // index_in_sstable
				if (j >= prefix.size()) continue;
				auto count_it = prefix[j].count.find(idx);
				auto start_it = prefix[j].start.find(idx);
				if (count_it == prefix[j].count.end() || start_it == prefix[j].start.end()) continue;
				size_t len = count_it->second;
				if (len == 0) continue;
				LcaSeg s;
				s.doc_id = dids[p].first;
				s.len = len;
				s.disk_bm = &R.bitmap_lca[j];
				s.disk_n = prefix[j].n_lca;
				s.disk_start = start_it->second;
				s.parser = R.parsers[j].get();
				if (j < R.file_metadata.size() && R.file_metadata[j]) {
					s.disk_level = static_cast<int64_t>(R.file_metadata[j]->level);
					s.disk_file_id = static_cast<int64_t>(R.file_metadata[j]->file_id);
				} else {
					s.disk_level = static_cast<int64_t>(r);
					s.disk_file_id = -1;
				}
				out.push_back(s);
			}
			// L1+ files are range-disjoint, but L0 files may overlap and are stored
			// parser-by-parser. Sort the candidate segments so duplicate doc_ids from
			// different files in the same level become adjacent for the k-way merge.
			std::stable_sort(out.begin(), out.end(),
				[](const LcaSeg& a, const LcaSeg& b) { return a.doc_id < b.doc_id; });
		}
		}
		// ---- 3. k 路归并：对命中 >=2 条流的 doc_id 做左对齐 OR 并写回 ----
		QueryStageTimer stage_merge("sync_kway_merge_or");
		std::vector<size_t> cur(streams.size(), 0);
		struct HeapItem {
			doc_id_t doc_id;
			size_t stream;
			bool operator>(const HeapItem& other) const {
				if (doc_id != other.doc_id) return doc_id > other.doc_id;
				return stream > other.stream;
			}
		};
		std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> heap;
		for (size_t i = 0; i < streams.size(); ++i) {
			if (!streams[i].empty()) heap.push({streams[i][0].doc_id, i});
		}
		std::vector<LcaSeg*> parts; // 当前 doc_id 命中的所有位段
		// BLEND_SYNC_OLD_POSITION_ALIGN=1 强制旧的「doc 内按位置左对齐」路径，
		// 仅用于 A/B 验证 deep-append 回归；正常路径不使用。
		const bool force_old_align = std::getenv("BLEND_SYNC_OLD_POSITION_ALIGN") != nullptr;
		while (!heap.empty()) {
			// 3a. 堆顶给出各流当前游标的最小 doc_id，复杂度从
			// O(stream_count) 降为 O(log(stream_count))。
			doc_id_t best = heap.top().doc_id;
			parts.clear();
			// 3b. 收集所有等于 best 的位段，并推进对应流的游标。
			while (!heap.empty() && heap.top().doc_id == best) {
				size_t i = heap.top().stream;
				heap.pop();
				parts.push_back(&streams[i][cur[i]++]);
				if (cur[i] < streams[i].size())
					heap.push({streams[i][cur[i]].doc_id, i});
			}
		// 3c. 只有真正跨 >=2 个位段的 doc_id 才需要互通。
		// 注意按【位段】而非【流】判定：同一 doc 在同层多个 L0 文件中的位段
		// 属于同一条流，但它们同样是跨文件版本关系，必须互通（否则同层
		// 多文件场景下基线文件的 lca 位拿不到新文件的选择结果，y 投影丢值）。
		if (parts.size() < 2) continue;
			const CollectionSchema* schema = collection ? collection->schema.get() : nullptr;
			// 规范来源 = 最新可见版本：内存优先（时间戳最大），否则 level 最小、
			// file_id 最大。它既用于元素下标规范化，也用于过滤字段的覆盖语义：
			// 规范来源中存在的元素，其命中与否由规范来源决定，旧来源不再 OR 进来。
			size_t canon = SIZE_MAX;
			for (size_t pi = 0; pi < parts.size(); ++pi) {
				LcaSeg* s = parts[pi];
				if (!s->is_mem || !s->mem_entry) continue;
				if (canon == SIZE_MAX || !parts[canon]->is_mem ||
					s->mem_entry->timestamp > parts[canon]->mem_entry->timestamp)
					canon = pi;
			}
			if (canon == SIZE_MAX) {
				for (size_t pi = 0; pi < parts.size(); ++pi) {
					LcaSeg* s = parts[pi];
					if (s->is_mem) continue;
					if (canon == SIZE_MAX ||
						s->disk_level < parts[canon]->disk_level ||
						(s->disk_level == parts[canon]->disk_level &&
						 s->disk_file_id > parts[canon]->disk_file_id))
						canon = pi;
				}
			}
			bool aligned_by_key = false;
			if (!force_old_align && schema && lca_field_id < schema->is_leaf.size() && !schema->is_leaf[lca_field_id]) {
				// 3d. 按 pk 路径（逻辑身份）对齐：同一逻辑元素在不同版本中的本地出现
				// 下标可能不同（例如 O1 内追加 L2 会把旧 O2/L1 的 doc 内偏移从 1 变 2）。
				std::vector<std::unordered_map<std::string, uint32_t>> keymaps(parts.size());
				bool keys_ok = true;
				for (size_t pi = 0; pi < parts.size() && keys_ok; ++pi) {
					LcaSeg* s = parts[pi];
					if (s->len == 0) continue;
					if (s->is_mem)
						keys_ok = build_memory_lca_keymap(s->mem_entry, s->mem_ptr, s->len, keymaps[pi]);
					else
						keys_ok = build_disk_lca_keymap(s->parser, s->doc_id, lca_field_id, s->len, keymaps[pi]);
				}
				if (keys_ok) {
					if (canon != SIZE_MAX) {
						// (1) 规范来源中存在的元素：由规范来源决定命中与否，
						// 旧来源即使有命中也不再 OR 进来（新版值覆盖旧版值）。
						for (const auto& kv : keymaps[canon]) {
							const int hit = parts[canon]->get(kv.second);
							for (size_t qi = 0; qi < parts.size(); ++qi) {
								auto it = keymaps[qi].find(kv.first);
								if (it != keymaps[qi].end()) parts[qi]->set(it->second, hit);
							}
						}
						// (2) 规范来源中不存在的元素（partial version）：在包含它的
						// 旧来源之间 OR，并写回所有包含该 key 的来源。
						for (size_t pi = 0; pi < parts.size(); ++pi) {
							if (pi == canon) continue;
							for (const auto& kv : keymaps[pi]) {
								if (keymaps[canon].find(kv.first) != keymaps[canon].end()) continue;
								int hit = 0;
								for (size_t qi = 0; qi < parts.size(); ++qi) {
									auto it = keymaps[qi].find(kv.first);
									if (it != keymaps[qi].end() && parts[qi]->get(it->second)) {
										hit = 1;
										break;
									}
								}
								for (size_t qi = 0; qi < parts.size(); ++qi) {
									auto it = keymaps[qi].find(kv.first);
									if (it != keymaps[qi].end()) parts[qi]->set(it->second, hit);
								}
							}
						}
					} else {
						// 无法确定版本顺序：退回按 key 的 OR。
						for (size_t pi = 0; pi < parts.size(); ++pi) {
							LcaSeg* s = parts[pi];
							for (const auto& kv : keymaps[pi]) {
								if (!s->get(kv.second)) continue;
								for (size_t qi = 0; qi < parts.size(); ++qi) {
									if (qi == pi) continue;
									auto it = keymaps[qi].find(kv.first);
									if (it != keymaps[qi].end()) parts[qi]->set_one(it->second);
								}
							}
						}
					}
					// QueryElements 把各来源的下标映射到规范来源下标空间，
					// 以匹配 ProjectedElements「最新层为 base」的语义。
					// 旧版本的元素集合必须是新版本的子集；否则说明出现删除/重排等
					// 当前更新模型不支持的结构变化，不做下标规范化（仍保留按 key 的 OR）。
					if (canon != SIZE_MAX && !keymaps[canon].empty() &&
						keymaps[canon].size() == parts[canon]->len) {
						bool complete = true;
						std::vector<std::vector<uint32_t>> maps(parts.size());
						for (size_t pi = 0; pi < parts.size() && complete; ++pi) {
							maps[pi].assign(parts[pi]->len, std::numeric_limits<uint32_t>::max());
							for (const auto& kv : keymaps[pi]) {
								auto it = keymaps[canon].find(kv.first);
								if (it == keymaps[canon].end()) { complete = false; break; }
								maps[pi][kv.second] = it->second;
							}
						}
						if (complete) {
							auto align = std::make_shared<LcaElementAlignment>();
							for (size_t pi = 0; pi < parts.size(); ++pi) {
								LcaSeg* s = parts[pi];
								if (s->is_mem) {
									if (s->mem_entry) align->mem_to_canonical[s->mem_entry] = std::move(maps[pi]);
								} else if (s->parser) {
									align->disk_to_canonical[s->parser] = std::move(maps[pi]);
								}
							}
							last_lca_element_alignment[parts[0]->doc_id] = std::move(align);
						}
					}
					aligned_by_key = true;
				}
			}
			if (!aligned_by_key) {
				// 旧路径：仅当无法建立 pk 路径身份时使用（LCA 为叶子、结构缺失或身份
				// 不唯一）。规范来源存在的位段由规范来源决定，其余位置在旧来源间 OR。
				size_t L = 0;
				for (auto* s : parts) L = std::max(L, s->len);
				if (force_old_align || canon == SIZE_MAX) {
					for (size_t k = 0; k < L; k++) {
						int o = 0;
						for (auto* s : parts) if (s->get(k)) { o = 1; break; }
						if (o) for (auto* s : parts) s->set_one(k);
					}
				} else {
					for (size_t k = 0; k < L; k++) {
						int v = 0;
						if (k < parts[canon]->len) {
							v = parts[canon]->get(k);
						} else {
							for (auto* s : parts) if (s->get(k)) { v = 1; break; }
						}
						for (auto* s : parts) s->set(k, v);
					}
				}
			}
		}
	}
	// 将string转换为对应类型的值
	template<typename T>
	T Transaction::string_to_value(const std::string& str) {
		if constexpr (std::is_same_v<T, uint8_t>) {
			return static_cast<uint8_t>(std::stoul(str));
		} else if constexpr (std::is_same_v<T, int32_t>) {
			return std::stoi(str);
		} else if constexpr (std::is_same_v<T, int64_t>) {
			return std::stoll(str);
		} else if constexpr (std::is_same_v<T, double>) {
			return std::stod(str);
		} else if constexpr (std::is_same_v<T, std::string>) {
			return str;  // 字符串直接返回
		} else {
			static_assert(sizeof(T) == 0, "Unsupported type for string_to_value");
		}
	}

	std::shared_ptr<CollectionQueryLayout>
	Transaction::get_or_build_query_layout(Collection* collection)
	{
		const collection_id_t collection_id = collection->collection_id;
		// First reuse the layout held by this transaction.  Parser handles are
		// transaction-local because their columnar read buffers are mutable.
		if (!query_layout || query_layout->collection_id != collection_id ||
			query_layout->version_identity != version) {
			if (version) {
				std::lock_guard<std::mutex> snapshot_lock(version->query_layout_mutex);
				auto cached = version->query_layouts.find(collection_id);
				if (cached != version->query_layouts.end() && cached->second &&
					cached->second->version_identity == version) {
					query_layout = cached->second;
					if (g_query_stage_profile)
						g_query_stage_profile->add_counter("query_layout_cache_hits", 1);
				} else {
					if (g_query_stage_profile)
						g_query_stage_profile->add_counter("query_layout_cache_misses", 1);
					QueryStageTimer build_timer("query_layout_build");
					auto built = std::make_shared<CollectionQueryLayout>();
					built->collection_id = collection_id;
					built->version_identity = version;
					if (collection_id < version->FileIndex.size()) {
						for (auto& level : version->FileIndex[collection_id]) {
							std::vector<FileMetaData*> files;
							for (auto* file : level) if (file) files.push_back(file);
							built->level_files.push_back(std::move(files));
						}
					}
					built->level_file_doc_order.resize(built->level_files.size());
					built->level_file_layouts.resize(built->level_files.size());
					built->level_field_layouts.resize(built->level_files.size());
					built->level_doc_ids.resize(built->level_files.size());
					built->level_parser_ids.resize(built->level_files.size());
					uint64_t doc_order_hits = 0, doc_order_misses = 0, doc_order_build_bytes = 0;
					uint64_t field_layout_hits = 0, field_layout_misses = 0;
					for (size_t level = 0; level < built->level_files.size(); ++level) {
						auto& files = built->level_files[level];
						auto& orders = built->level_file_doc_order[level];
						auto& file_layouts = built->level_file_layouts[level];
						auto& layouts = built->level_field_layouts[level];
						orders.reserve(files.size());
						file_layouts.reserve(files.size());
						layouts.reserve(files.size());
						for (FileMetaData* file : files) {
							std::shared_ptr<SstableQueryIndex> index;
							{
								std::lock_guard<std::mutex> lock(file->query_index_mutex);
								if (!file->query_index) file->query_index = std::make_shared<SstableQueryIndex>();
								index = file->query_index;
								std::unique_ptr<DocumentSSTableParser> layout_parser;
								auto get_layout_parser = [&]() -> DocumentSSTableParser& {
									if (!layout_parser) {
										layout_parser = std::make_unique<DocumentSSTableParser>(
											db->ReaderCaches->find(file), db->options,
											collection->schema, index->file_layout);
									}
									return *layout_parser;
								};
								if (!index->doc_ids_ready) {
									auto& parser = get_layout_parser();
									while (parser.getNextDocMsg()) index->doc_ids.push_back(parser.getNowDocId());
									index->doc_ids_ready = true;
									++doc_order_misses;
									doc_order_build_bytes += index->doc_ids.size() * sizeof(doc_id_t);
								} else {
									++doc_order_hits;
								}
								if (index->field_layouts.size() < collection->schema->fields.size())
									index->field_layouts.resize(collection->schema->fields.size());
								for (field_type_t field = 0; field < collection->schema->fields.size(); ++field) {
									if (index->field_layouts[field]) {
										++field_layout_hits;
										continue;
									}
									index->field_layouts[field] = std::make_shared<const SstableFieldLayout>(
										get_layout_parser().getFieldLayout(field));
									++field_layout_misses;
								}
								if (!index->file_layout) {
									auto& parser = get_layout_parser();
									auto file_layout = std::make_shared<SstableFileLayout>();
									file_layout->fields.reserve(index->field_layouts.size());
									for (const auto& field_layout : index->field_layouts)
										file_layout->fields.push_back(field_layout ? *field_layout : SstableFieldLayout{});
									file_layout->columnar_data_offset = parser.getColumnarDataOffset();
									file_layout->doc_msg_list_offset = parser.getDocMsgListOffset();
									file_layout->columnar_data_offset_list_offset = parser.getColumnarDataOffsetListOffset();
									file_layout->doc_count = parser.getDocCount();
									index->file_layout = std::move(file_layout);
								}
							}
							orders.emplace_back(index, &index->doc_ids);
							file_layouts.push_back(index->file_layout);
							layouts.push_back(index->field_layouts);
						}
						auto doc_ids = std::make_shared<std::vector<std::pair<doc_id_t, size_t>>>();
						auto parser_ids = std::make_shared<std::vector<std::pair<size_t, size_t>>>();
						for (size_t file = 0; file < orders.size(); ++file) {
							const size_t begin = doc_ids->size();
							const auto& order = *orders[file];
							for (size_t index = 0; index < order.size(); ++index)
								doc_ids->emplace_back(order[index], index);
							if (doc_ids->size() != begin) parser_ids->emplace_back(file, doc_ids->size());
							std::unordered_set<doc_id_t> seen(order.begin(), order.end());
							for (doc_id_t doc_id : seen) ++built->disk_file_count[doc_id];
						}
						built->level_doc_ids[level] = std::move(doc_ids);
						built->level_parser_ids[level] = std::move(parser_ids);
					}
					auto disk_sync_candidates = std::make_shared<SyncCandidateSet>();
					for (const auto& [doc_id, file_count] : built->disk_file_count)
						if (file_count > 1) disk_sync_candidates->insert(doc_id);
					built->disk_sync_candidates = std::move(disk_sync_candidates);
					if (g_query_stage_profile) {
						g_query_stage_profile->add_counter("query_layout_builds", 1);
						g_query_stage_profile->add_counter("doc_order_cache_hits", doc_order_hits);
						g_query_stage_profile->add_counter("doc_order_cache_misses", doc_order_misses);
						g_query_stage_profile->add_counter("doc_order_build_bytes", doc_order_build_bytes);
						g_query_stage_profile->add_counter("doc_order_copy_bytes", 0);
						g_query_stage_profile->add_counter("field_layout_cache_hits", field_layout_hits);
						g_query_stage_profile->add_counter("field_layout_cache_misses", field_layout_misses);
					}
					version->query_layouts[collection_id] = built;
					query_layout = std::move(built);
				}
			} else {
				// A transaction without a Version has no stable SSTable snapshot.
				// Keep the empty layout so callers still have a well-defined path.
				if (g_query_stage_profile)
					g_query_stage_profile->add_counter("query_layout_cache_misses", 1);
				query_layout = std::make_shared<CollectionQueryLayout>();
				query_layout->collection_id = collection_id;
				query_layout->version_identity = nullptr;
			}
		}

		// Build parser handles after layout publication. They are deliberately not
		// placed in Version::query_layouts because each parser owns mutable buffers.
		if (query_parsers.size() != query_layout->level_files.size()) {
			query_parsers.clear();
			query_parsers.resize(query_layout->level_files.size());
		}
		uint64_t parser_builds = 0;
		for (size_t level = 0; level < query_layout->level_files.size(); ++level) {
			if (query_parsers[level].size() != query_layout->level_files[level].size()) {
				query_parsers[level].clear();
				query_parsers[level].reserve(query_layout->level_files[level].size());
					for (size_t file_index = 0; file_index < query_layout->level_files[level].size(); ++file_index) {
						FileMetaData* file = query_layout->level_files[level][file_index];
						std::shared_ptr<const SstableFileLayout> cached_layout;
						if (level < query_layout->level_file_layouts.size() &&
							file_index < query_layout->level_file_layouts[level].size())
							cached_layout = query_layout->level_file_layouts[level][file_index];
						query_parsers[level].push_back(std::make_shared<DocumentSSTableParser>(
							db->ReaderCaches->find(file), db->options, collection->schema,
							cached_layout, file));
					++parser_builds;
				}
			}
		}
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("query_parser_builds", parser_builds);
			g_query_stage_profile->add_counter("doc_order_copy_bytes", 0);
		}
		return query_layout;
	}
	// ==================== run_x_to_y_pipeline（QueryDocuments / QueryElements 共用） ====================
	// 组装内存 + 磁盘各层输入，调用 filter_from_x_to_y，返回 (内存 y 结果, 磁盘各层 y 结果)。
	template<typename T>
	std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::run_x_to_y_pipeline(
		Collection* collection, field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x)
	{
		auto schema = collection->schema;
		collection_id_t collection_id = collection->collection_id;
		time_t t = read_epoch;
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		// ---------- A. 复用当前 transaction snapshot 的磁盘查询布局 ----------
		std::unique_ptr<QueryStageTimer> stage_prepare_disk;
		if (g_query_stage_profile)
			stage_prepare_disk = std::make_unique<QueryStageTimer>("prepare_disk_files");
		auto layout = get_or_build_query_layout(collection);
		const auto& level_files = layout->level_files;
		const auto& level_parsers = query_parsers;
		const auto& level_file_doc_order = layout->level_file_doc_order;
		stage_prepare_disk.reset();
		// ---------- B. 枚举内存所有 doc：active shard + 各 pending immutable shard ----------
		// 说明：批量 fresh 写入会不断触发 switch_active_shard，大量 doc 落入尚未 flush 的
		// pending shard；查询若只读 active shard 会遗漏这些 doc。这里把 active + 所有
		// pending shard 的 doc 统一枚举，并用 mem_shards 记录每个 doc 所在的 shard。
		std::unique_ptr<QueryStageTimer> stage_prepare_memory;
		if (g_query_stage_profile)
			stage_prepare_memory = std::make_unique<QueryStageTimer>("prepare_memory_shards");
		auto shard = collection->get_active_shard();
		std::vector<std::pair<doc_id_t, idx_t>> mem_docs;
		std::vector<DocumentShard*> mem_shards;          // 与 mem_docs 一一对应
		std::unordered_map<doc_id_t, size_t> memory_source_count;
		// Carry owning references into MemoryXYNodeInfo. A bitmap query performs
		// several later projection/aggregation passes after this setup returns;
		// keeping them only in this stack frame races CompactLoop's pending-shard
		// removal and causes a raw DocumentShard* use-after-free.
		std::vector<std::shared_ptr<DocumentShard>> shard_keepalive;
		std::vector<PendingShardInfo> pending_infos;
		{
			std::shared_lock<wp_shared_mutex> version_lock(db->version_mutex);
			shard = collection->get_active_shard();
			if (version) pending_infos = version->GetPendingShards();
		}
		auto collect_visible = [&](const std::shared_ptr<DocumentShard>& source) {
			if (!source || std::find(shard_keepalive.begin(), shard_keepalive.end(), source) != shard_keepalive.end()) return;
			shard_keepalive.push_back(source);
			std::shared_lock<wp_shared_mutex> lk(source->mutex);
			SkipListType::Accessor acc(source->doc_id2pool_index);
			for (auto it = acc.begin(); it != acc.end(); ++it) {
				idx_t pool = it->second;
				while (pool != NONEINDEX && source->doc_pool[pool].timestamp > t)
					pool = source->doc_pool[pool].prev_version;
				if (pool == NONEINDEX) continue;
				mem_docs.emplace_back(it->first, pool);
				mem_shards.push_back(source.get());
				memory_source_count[it->first]++;
			}
		};
		collect_visible(shard);
		for (const auto& pending : pending_infos) {
			if (pending.collection_id == collection_id) collect_visible(pending.shard);
		}
		const bool select_full_version = !DocumentEntry::partial_column_updates_enabled() &&
			std::getenv("BLEND_SYNC_OLD_POSITION_ALIGN") == nullptr;
		if (select_full_version) {
			std::unordered_map<doc_id_t, std::pair<time_t, size_t>> newest;
			for (size_t i = 0; i < mem_docs.size(); ++i) {
				auto* source = mem_shards[i];
				std::shared_lock<wp_shared_mutex> lock(source->mutex);
				const auto epoch = source->doc_pool[mem_docs[i].second].timestamp;
				auto [it, added] = newest.try_emplace(mem_docs[i].first, epoch, i);
				if (!added && epoch > it->second.first) it->second = {epoch, i};
			}
			size_t kept = 0;
			for (size_t i = 0; i < mem_docs.size(); ++i) {
				if (newest.at(mem_docs[i].first).second != i) continue;
				mem_docs[kept] = mem_docs[i];
				mem_shards[kept++] = mem_shards[i];
			}
			mem_docs.resize(kept);
			mem_shards.resize(kept);
		}
		stage_prepare_memory.reset();
		// ---------- C. 统计每个 doc_id 出现的文件数（内存 + 各磁盘文件） ----------
		// 所有磁盘文档都必须进入 bitmap 管线；只有重复出现在多路中的文档
		// 才需要 sync_multi_layer_doc_ids 做 OR 互通。此前这里把「是否需要
		// 互通」误用成了「是否允许进入查询」，导致只存在于单个 SSTable
		// 的文档被整个查询排除。
		std::unique_ptr<QueryStageTimer> stage_build_disk;
		if (g_query_stage_profile)
			stage_build_disk = std::make_unique<QueryStageTimer>("build_disk_bitmaps");
		auto sync_candidates = std::make_shared<SyncCandidateSet>();
		if (layout->disk_sync_candidates) *sync_candidates = *layout->disk_sync_candidates;
		for (const auto& [doc_id, source_count] : memory_source_count) {
			if (source_count > 1 || layout->disk_file_count.find(doc_id) != layout->disk_file_count.end())
				sync_candidates->insert(doc_id);
		}
		std::unordered_map<doc_id_t, std::pair<size_t, idx_t>> newest_disk;
		if (select_full_version && !sync_candidates->empty()) {
			for (size_t lv = 0; lv < level_files.size(); ++lv) {
				for (size_t fi = 0; fi < level_files[lv].size(); ++fi) {
					const auto file_id = level_files[lv][fi]->file_id;
					for (const auto doc : *level_file_doc_order[lv][fi]) {
						if (!sync_candidates->count(doc) || memory_source_count.count(doc)) continue;
						auto [it, inserted] = newest_disk.try_emplace(doc, lv, file_id);
						if (!inserted && lv == it->second.first && file_id > it->second.second)
							it->second.second = file_id;
					}
				}
			}
		}
		// ---------- D. 构造磁盘每层的 DiskXYResult（seed：属性 x 全 1 位图） ----------
		std::vector<DiskXYResult> disk_x_results;
		disk_x_results.reserve(level_files.size());
		size_t physical_disk_docs = 0;
		size_t sync_disk_occurrences = 0;
		for (size_t lv = 0; lv < level_files.size(); ++lv) {
			if (level_parsers[lv].empty()) continue;
			// 全部 doc_ids（按文件内顺序保留 index_in_sstable）。跨文件/内存
			// 重复 doc 的位图会在 sync_multi_layer_doc_ids 中合并；单路 doc
			// 直接沿自己的 X->LCA->Y 路径计算。
			auto doc_ids = layout->level_doc_ids[lv];
			auto parser_ids = layout->level_parser_ids[lv];
			auto sync_doc_ids = std::make_shared<std::vector<std::pair<doc_id_t, size_t>>>();
			auto sync_parser_ids = std::make_shared<std::vector<std::pair<size_t, size_t>>>();
			std::vector<std::vector<size_t>> hidden_docs(level_parsers[lv].size());
			for (size_t fi = 0; fi < level_file_doc_order[lv].size(); ++fi) {
				if (sync_candidates->empty()) break;
				size_t sync_cnt_before = sync_doc_ids->size();
				const auto& order = *level_file_doc_order[lv][fi];
				for (size_t idx = 0; idx < order.size(); ++idx) {
					const auto doc = order[idx];
					if (!sync_candidates->count(doc)) continue;
					if (select_full_version) {
						const auto best = newest_disk.find(doc);
						if (memory_source_count.count(doc) || (best != newest_disk.end() &&
							best->second != std::make_pair(lv, level_files[lv][fi]->file_id)))
							hidden_docs[fi].push_back(idx);
					} else {
						sync_doc_ids->emplace_back(doc, idx);
					}
				}
				if (sync_doc_ids->size() > sync_cnt_before)
					sync_parser_ids->push_back(std::make_pair(fi, sync_doc_ids->size()));
			}
			DiskXYResult R(doc_ids, parser_ids, level_parsers[lv]);
			R.sync_candidates = DiskSyncCandidates(sync_doc_ids, sync_parser_ids);
			physical_disk_docs += doc_ids->size();
			sync_disk_occurrences += sync_doc_ids->size();
			R.file_metadata = level_files[lv];
			for (size_t j = 0; j < level_parsers[lv].size(); ++j) {
				size_t nx = field_id_x < layout->level_field_layouts[lv][j].size() &&
					layout->level_field_layouts[lv][j][field_id_x]
					? layout->level_field_layouts[lv][j][field_id_x]->value_count : 0;
				R.bitmap_xy[j] = make_all_ones_bitmap(nx);
				if (nx && !hidden_docs[j].empty()) {
					auto& parser = *level_parsers[lv][j];
					const auto bounds = ensure_lca_boundary_index(level_files[lv][j], parser, field_id_x);
					std::vector<uint64_t> non_null;
					parser.get_all_null_mask_for_field_id(field_id_x, non_null);
					const size_t offset = (64 - bounds->n_lca % 64) % 64;
					const size_t compact_offset = (64 - nx % 64) % 64;
					size_t compact = 0;
					size_t hidden = 0;
					for (size_t doc = 0; doc < bounds->doc_start.size(); ++doc) {
						const bool exclude = hidden < hidden_docs[j].size() && hidden_docs[j][hidden] == doc;
						const size_t end = bounds->doc_start[doc] + bounds->doc_len[doc];
						for (size_t i = bounds->doc_start[doc]; i < end; ++i) {
							const size_t pos = offset + i;
							if (!(non_null[pos / 64] & (1ULL << (63 - pos % 64)))) continue;
							const size_t bit = compact_offset + compact++;
							if (exclude) R.bitmap_xy[j][bit / 64] &= ~(1ULL << (63 - bit % 64));
						}
						if (exclude && ++hidden == hidden_docs[j].size()) break;
					}
				}
			}
				disk_x_results.push_back(std::move(R));
			}
		if (g_query_stage_profile) {
			g_query_stage_profile->add_counter("physical_disk_docs", physical_disk_docs);
			g_query_stage_profile->add_counter("sync_candidate_unique_docs", sync_candidates->size());
			g_query_stage_profile->add_counter("sync_candidate_disk_occurrences", sync_disk_occurrences);
		}
		stage_build_disk.reset();
		// ---------- E. 构造内存 MemoryXYNodeInfo（属性 x 的节点） ----------
	// 所有内存 shard 的 doc 归并在 slot[0]，doc_shards[0] 记录每个 doc 的实际 shard。
	// 批量按 shard 加锁：避免逐文档 shared_lock 导致写者 unique_lock 饥饿。
		std::unique_ptr<QueryStageTimer> stage_build_memory;
		if (g_query_stage_profile)
			stage_build_memory = std::make_unique<QueryStageTimer>("build_memory_bitmap");
	MemoryXYNodeInfo memory_xy;
	memory_xy.doc_ids[0] = mem_docs;
	memory_xy.doc_shards[0] = mem_shards;
	memory_xy.shard_keepalive = std::move(shard_keepalive);
	memory_xy.sync_candidates = std::move(sync_candidates);
	{
		struct MemDocInfo { bool valid = false; bool deleted = true; std::vector<size_t> positions; };
		std::vector<MemDocInfo> doc_infos(mem_docs.size());
		std::unordered_map<DocumentShard*, std::vector<size_t>> shard_groups;
		for (size_t di = 0; di < mem_docs.size(); ++di)
			shard_groups[mem_shards[di]].push_back(di);
		for (auto& [sh, indices] : shard_groups) {
			std::shared_lock<wp_shared_mutex> lk(sh->mutex);
			for (size_t di : indices) {
				idx_t pool_index = mem_docs[di].second;
				if (pool_index < sh->doc_pool.size()) {
					auto& entry = sh->doc_pool[pool_index];
					doc_infos[di].valid = true;
					doc_infos[di].deleted = entry.deleted;
					if (!entry.deleted && field_id_x < entry.positions_by_field_id.size())
						doc_infos[di].positions = entry.positions_by_field_id[field_id_x];
				}
			}
		}
		for (size_t di = 0; di < mem_docs.size(); ++di) {
			if (doc_infos[di].valid && !doc_infos[di].deleted) {
				for (size_t node_idx : doc_infos[di].positions)
					memory_xy.xy_index_in_json_field_pool.push_back(static_cast<uint16_t>(node_idx));
			}
			memory_xy.xy_index_ranges[0].push_back(memory_xy.xy_index_in_json_field_pool.size());
		}
		stage_build_memory.reset();
	}
	// ---------- F. 执行 x->y 过滤（含跨层互通） ----------
	const bool skip_sync = std::getenv("BLEND_SKIP_SYNC") != nullptr;
	// 每次管线都重建跨层元素对齐，避免上一次查询的下标映射泄漏到本次结果。
	last_lca_element_alignment.clear();
	return filter_from_x_to_y<T>(
		collection, field_id_x, field_id_y, filter_x, disk_x_results, memory_xy, t,
		true, !skip_sync);
	}
	// ==================== QueryDocuments 端到端查询 ====================
	// 调用共用管线，再从结果中收集被选中的 doc_id（y 位段存在任一 1 位即被选中）。
	template<typename T>
	std::vector<doc_id_t> Transaction::QueryDocuments(collection_id_t collection_id,
		field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x)
	{
		std::set<doc_id_t> selected;
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) return {};
		auto schema = collection->schema;
		if (!schema) return {};
		auto [result_mem, result_disk] = run_x_to_y_pipeline<T>(
			collection.get(), field_id_x, field_id_y, filter_x);
	// ---------- G. 仅收集至少有一个非空 y 的内存文档，与磁盘紧凑位图一致 ----------
		{
			const auto& md = result_mem.doc_ids[0];
			const auto& shards = result_mem.doc_shards[0];
			const auto& ranges = result_mem.xy_index_ranges[0];
			const auto& nodes = result_mem.xy_index_in_json_field_pool;
			const bool y_is_leaf = schema->is_leaf[field_id_y];
			size_t begin = 0;
			for (size_t i = 0; i < md.size() && i < ranges.size(); ++i) {
				const size_t end = ranges[i];
				if (end > begin) {
					if (!y_is_leaf) {
						selected.insert(md[i].first);
					} else if (auto* shard = shards[i]) {
						std::shared_lock<wp_shared_mutex> lk(shard->mutex);
						const auto pool = md[i].second;
						if (pool < shard->doc_pool.size()) {
							const auto& entry = shard->doc_pool[pool];
							for (size_t j = begin; j < end; ++j) {
								if (entry.json_field_pool[nodes[j]].end != NULL_LEAF_END) {
									selected.insert(md[i].first);
									break;
								}
							}
						}
					}
				}
				begin = end;
			}
		}
		// ---------- H. 收集磁盘被选中的 doc（其 y 紧凑位段存在任一 1 位） ----------
		// 改造：用 y 的 k=1 level mask（y_to_root，doc 边界）+ null_mask_y 推导每个 doc
		// 在紧凑 bitmap_y 中的 [start, count) 位段，替代原来读树结构逐三元组数 y 的慢路径。
		for (size_t lv = 0; lv < result_disk.size(); ++lv) {
			auto& R = result_disk[lv];
			for (size_t j = 0; j < R.parsers.size(); ++j) {
				auto& parser = R.parsers[j];
				size_t n_y = parser->getFieldTypeCount(field_id_y);
				auto& bm = R.bitmap_xy[j];
				if (n_y == 0) continue;
				size_t n_y_include_null = parser->getFieldTypeIncludeNullCount(field_id_y);
				size_t doc_count = parser->getDocCount();
				// 读取 y 的 k=1 level mask（y_to_root，doc 边界标记）和 null_mask
				std::vector<uint64_t> y_to_root_mask, null_mask_y;
					parser->get_to_root_mask_for_field_id(field_id_y, y_to_root_mask);
				parser->get_all_null_mask_for_field_id(field_id_y, null_mask_y);
				// 扫描 y_to_root mask 的 1 位置 → doc 边界（同 lca_to_root 的 run-start 编码）
				std::vector<size_t> boundaries;
				boundaries.push_back(0); // 隐式首边界
				for (size_t i = 0; i < n_y_include_null; i++) {
					if (sync_get_bit(y_to_root_mask, n_y_include_null, i)) {
						boundaries.push_back(i + 1);
					}
				}
				size_t n_docs_with_y = boundaries.size() - 1; // 最后一个是哨兵
			if (n_docs_with_y != doc_count) {
				g_query_y_fallback.fetch_add(1, std::memory_order_relaxed);
				// Fallback: some docs don't have y elements (empty GROUPARRAY).
				// Iterate all docs, read tree structure to count y per doc.
				FileReader* rd_fallback = parser->getReader();
				if (!rd_fallback) continue;
				rd_fallback->AddRef();
				DocumentSSTableParser tmp_fb(rd_fallback, db->options, schema);
				size_t compact_running_fb = 0;
				for (size_t kk = 0; kk < doc_count; kk++) {
					tmp_fb.getNextDocMsg();
					doc_id_t dd = tmp_fb.getNowDocId();
					tmp_fb.getNextDocTreeStructure();
					auto& md_fb = tmp_fb.getNowDocMetadata();
					auto& ts_fb = tmp_fb.getNowDocTreeStructure();
					size_t y_cnt = 0;
					for (size_t i = 0; i < md_fb.size(); i++) {
						if (md_fb[i].first == field_id_y && ts_fb[i] == 0 &&
						    md_fb[i].second != std::numeric_limits<field_value_pos_in_columnar_data_t>::max())
							y_cnt++;
					}
					bool sel_fb = false;
					for (size_t kk2 = 0; kk2 < y_cnt; ++kk2)
						if (sync_get_bit(bm, n_y, compact_running_fb + kk2)) { sel_fb = true; break; }
					if (sel_fb) selected.insert(dd);
					compact_running_fb += y_cnt;
				}
				// tmp_fb owns the AddRef returned above via FileReaderRef.
				// Do not decrement it manually while tmp_fb is still alive.
				continue;
			}
			g_query_y_fast.fetch_add(1, std::memory_order_relaxed);
			// 预计算 null_mask 的前缀和，O(1) 查每 doc 的非 null y 个数
			std::vector<size_t> non_null_prefix(n_y_include_null + 1, 0);
			for (size_t i = 0; i < n_y_include_null; i++) {
				non_null_prefix[i + 1] = non_null_prefix[i] +
					(sync_get_bit(null_mask_y, n_y_include_null, i) ? 1 : 0);
			}
			FileReader* rd = parser->getReader();
			if (!rd) continue;
			rd->AddRef();
			DocumentSSTableParser tmp(rd, db->options, schema);
			size_t compact_running = 0;
			for (size_t k = 0; k < n_docs_with_y; k++) {
				tmp.getNextDocMsg();
				doc_id_t d = tmp.getNowDocId();
				size_t lo = boundaries[k];
				size_t hi = boundaries[k + 1];
				size_t c = non_null_prefix[hi] - non_null_prefix[lo];
				bool sel = false;
				for (size_t kk = 0; kk < c; ++kk)
					if (sync_get_bit(bm, n_y, compact_running + kk)) { sel = true; break; }
				if (sel) selected.insert(d);
				compact_running += c;
			}
			}
		}
	return std::vector<doc_id_t>(selected.begin(), selected.end());
}
// ==================== QueryElements：元素级选择（GROUP BY Stage 1） ====================
// 与 QueryDocuments 共用过滤管线，但收集阶段保留每个 doc 内被选中的 y 元素下标：
//   - 内存：选中的 y 节点 → 其在 positions_by_field_id[y] 中的排名（include-null 元素下标）；
//   - 磁盘快速路径：doc 的 y 紧凑位段中的 1 位 → 经 null_mask 前缀和翻译为 include-null 元素下标；
//   - 磁盘回退路径：读树结构，按 y 叶子的出现序（含 null）翻译；
//   - 跨层同一 doc 的元素下标先经 pk 路径对齐归一化到「最新来源」（ProjectedElements 的
//     base 空间），再并集；只有当 y 是 LCA 的直接子叶（下标 1:1）时才需要/能够归一化。
template<typename T>
std::vector<ElementSelection> Transaction::QueryElements(collection_id_t collection_id,
	field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x)
{
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection) return {};
	auto schema = collection->schema;
	if (!schema) return {};
	auto [result_mem, result_disk] = run_x_to_y_pipeline<T>(
		collection.get(), field_id_x, field_id_y, filter_x);
	// 归一化的前提：y 的父节点就是本次投影的 LCA 字段，此时 y 的 include-null 出现序
	// 与 LCA 元素出现序一一对应，可复用 sync 建立的 pk 路径 → 规范下标映射。
	const field_type_t field_id_lca = schema->getLCA(field_id_x, field_id_y);
	const bool element_index_aligned =
		field_id_lca != CollectionSchema::ROOT_LCA &&
		field_id_lca < schema->is_leaf.size() && !schema->is_leaf[field_id_lca] &&
		(field_id_y == field_id_lca ||
		 (field_id_y < schema->pre.size() && schema->pre[field_id_y] == field_id_lca));
	auto find_alignment = [&](doc_id_t d) -> const LcaElementAlignment* {
		if (!element_index_aligned) return nullptr;
		auto it = last_lca_element_alignment.find(d);
		return it == last_lca_element_alignment.end() ? nullptr : it->second.get();
	};
	std::map<doc_id_t, std::vector<uint32_t>> pos_map;
	// ---------- G'. 内存：选中的 y 节点 → positions_by_field_id[y] 中的元素下标 ----------
	{
		auto& md = result_mem.doc_ids[0];
		auto& ms = result_mem.doc_shards[0];
		auto& mr = result_mem.xy_index_ranges[0];
		// 按 shard 分组批量加锁，锁内仅拷贝 positions_by_field_id[y]（元素序、升序）。
		std::unordered_map<DocumentShard*, std::vector<size_t>> shard_groups;
		for (size_t i = 0; i < md.size(); ++i) shard_groups[ms[i]].push_back(i);
		std::vector<std::vector<size_t>> y_positions(md.size());
		std::vector<const DocumentEntry*> entry_ptrs(md.size(), nullptr);
		for (auto& [sh, idxs] : shard_groups) {
			std::shared_lock<wp_shared_mutex> lk(sh->mutex);
			for (size_t i : idxs) {
				idx_t pool_index = md[i].second;
				if (pool_index >= sh->doc_pool.size()) continue;
				auto& e = sh->doc_pool[pool_index];
				if (!e.deleted && field_id_y < e.positions_by_field_id.size()) {
					entry_ptrs[i] = &e;
					y_positions[i] = e.positions_by_field_id[field_id_y];
				}
			}
		}
		size_t begin = 0;
		for (size_t i = 0; i < md.size() && i < mr.size(); ++i) {
			size_t end = mr[i];
			if (end > begin && !y_positions[i].empty()) {
				auto& vec = pos_map[md[i].first];
				auto& poslist = y_positions[i];
				for (size_t j = begin; j < end; ++j) {
					uint16_t node = result_mem.xy_index_in_json_field_pool[j];
					auto it = std::lower_bound(poslist.begin(), poslist.end(), static_cast<size_t>(node));
					if (it == poslist.end() || *it != static_cast<size_t>(node)) continue;
					uint32_t pos = static_cast<uint32_t>(it - poslist.begin());
					if (const auto* align = find_alignment(md[i].first)) {
						auto mit = align->mem_to_canonical.find(entry_ptrs[i]);
						if (mit != align->mem_to_canonical.end() && pos < mit->second.size()) {
							const uint32_t canon = mit->second[pos];
							if (canon == std::numeric_limits<uint32_t>::max()) continue;
							pos = canon;
						}
					}
					vec.push_back(pos);
				}
			}
			begin = end;
		}
	}
	// ---------- H'. 磁盘：紧凑位段中的 1 位 → include-null 元素下标 ----------
	for (size_t lv = 0; lv < result_disk.size(); ++lv) {
		auto& R = result_disk[lv];
		for (size_t j = 0; j < R.parsers.size(); ++j) {
			auto& parser = R.parsers[j];
			size_t n_y = parser->getFieldTypeCount(field_id_y);
			auto& bm = R.bitmap_xy[j];
			if (n_y == 0) continue;
			size_t n_y_include_null = parser->getFieldTypeIncludeNullCount(field_id_y);
			size_t doc_count = parser->getDocCount();
			std::vector<uint64_t> y_to_root_mask, null_mask_y;
			parser->get_to_root_mask_for_field_id(field_id_y, y_to_root_mask);
			parser->get_all_null_mask_for_field_id(field_id_y, null_mask_y);
			// 该 parser 上「本地 LCA 元素下标 → 规范下标」的映射（仅跨层 doc 存在）。
			// y 是 LCA 直接子叶时 y 的 include-null 下标与该空间一一对应。
			auto disk_index_map_for = [&](doc_id_t d) -> const std::vector<uint32_t>* {
				if (!element_index_aligned) return nullptr;
				auto ait = last_lca_element_alignment.find(d);
				if (ait == last_lca_element_alignment.end() || !ait->second) return nullptr;
				auto mit = ait->second->disk_to_canonical.find(parser.get());
				return mit == ait->second->disk_to_canonical.end() ? nullptr : &mit->second;
			};
			std::vector<size_t> boundaries;
			boundaries.push_back(0);
			for (size_t i = 0; i < n_y_include_null; i++) {
				if (sync_get_bit(y_to_root_mask, n_y_include_null, i)) {
					boundaries.push_back(i + 1);
				}
			}
			size_t n_docs_with_y = boundaries.size() - 1;
			if (n_docs_with_y != doc_count) {
				// 回退路径：读树结构，按 y 叶子的出现序（含 null）翻译紧凑位
				// 注意引用计数约定：AddRef 的 +1 交给临时 parser 的 FileReaderRef 持有，
				// 其析构时 DecRef 配平，此处不得再显式 DecRef（否则会偷走 R.parsers[j] 的引用）。
				FileReader* rd_fallback = parser->getReader();
				if (!rd_fallback) continue;
				rd_fallback->AddRef();
				DocumentSSTableParser tmp_fb(rd_fallback, db->options, schema);
				size_t compact_running_fb = 0;
				for (size_t kk = 0; kk < doc_count; kk++) {
					tmp_fb.getNextDocMsg();
					doc_id_t dd = tmp_fb.getNowDocId();
					tmp_fb.getNextDocTreeStructure();
					auto& md_fb = tmp_fb.getNowDocMetadata();
					auto& ts_fb = tmp_fb.getNowDocTreeStructure();
					size_t elem_idx = 0;   // y 叶子的 include-null 出现序
					size_t nonnull = 0;    // y 叶子的非 null（紧凑）出现序
					std::vector<uint32_t>* vec = nullptr;
					const std::vector<uint32_t>* index_map = disk_index_map_for(dd);
					for (size_t i = 0; i < md_fb.size(); i++) {
						if (md_fb[i].first != field_id_y || ts_fb[i] != 0) continue;
						if (md_fb[i].second != std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) {
							if (sync_get_bit(bm, n_y, compact_running_fb + nonnull)) {
								uint32_t pos = static_cast<uint32_t>(elem_idx);
								bool keep = true;
								if (index_map && pos < index_map->size()) {
									const uint32_t canon = (*index_map)[pos];
									if (canon == std::numeric_limits<uint32_t>::max()) keep = false;
									else pos = canon;
								}
								if (keep) {
									if (!vec) vec = &pos_map[dd];
									vec->push_back(pos);
								}
							}
							nonnull++;
						}
						elem_idx++;
					}
					compact_running_fb += nonnull;
				}
				continue;
			}
			// 快速路径：null_mask 前缀和，O(1) 查每 doc 的非 null y 个数，
			// 并把紧凑位翻译为 include-null 元素下标（扫描 doc 的 [lo,hi) 区间）。
			std::vector<size_t> non_null_prefix(n_y_include_null + 1, 0);
			for (size_t i = 0; i < n_y_include_null; i++) {
				non_null_prefix[i + 1] = non_null_prefix[i] +
					(sync_get_bit(null_mask_y, n_y_include_null, i) ? 1 : 0);
			}
			FileReader* rd = parser->getReader();
			if (!rd) continue;
			rd->AddRef();
			DocumentSSTableParser tmp(rd, db->options, schema);
			size_t compact_running = 0;
			for (size_t k = 0; k < n_docs_with_y; k++) {
				tmp.getNextDocMsg();
				doc_id_t d = tmp.getNowDocId();
				size_t lo = boundaries[k];
				size_t hi = boundaries[k + 1];
				size_t c = non_null_prefix[hi] - non_null_prefix[lo];
				std::vector<uint32_t>* vec = nullptr;
				const std::vector<uint32_t>* index_map = disk_index_map_for(d);
				size_t kk = 0;
				for (size_t i = lo; i < hi && kk < c; ++i) {
					if (non_null_prefix[i + 1] == non_null_prefix[i]) continue; // null 占位
					if (sync_get_bit(bm, n_y, compact_running + kk)) {
						uint32_t pos = static_cast<uint32_t>(i - lo);
						bool keep = true;
						if (index_map && pos < index_map->size()) {
							const uint32_t canon = (*index_map)[pos];
							if (canon == std::numeric_limits<uint32_t>::max()) keep = false;
							else pos = canon;
						}
						if (keep) {
							if (!vec) vec = &pos_map[d];
							vec->push_back(pos);
						}
					}
					kk++;
				}
				compact_running += c;
			}
			// 注意：不显式 rd->DecRef()——AddRef 的 +1 由 tmp 的 FileReaderRef 析构配平。
		}
	}
	// ---------- 汇总：跨层并集，排序去重 ----------
	std::vector<ElementSelection> out;
	out.reserve(pos_map.size());
	for (auto& [d, v] : pos_map) {
		std::sort(v.begin(), v.end());
		v.erase(std::unique(v.begin(), v.end()), v.end());
		if (!v.empty()) out.push_back(ElementSelection{d, std::move(v)});
	}
	return out;
}
// ==================== Position-aware column projection ====================
namespace {
// 按 schema 类型分发，从 SSTable 列存中读取单个值并转为文本形式。
// pos == INF 表示 null 叶子；读取失败（含值尾部时间戳判定不可见）返回 nullopt。
std::optional<std::string> read_disk_value_as_string(
	DocumentSSTableParser& parser, const CollectionSchema* schema,
	field_type_t field_id, field_value_pos_in_columnar_data_t pos, time_t time)
{
	if (pos == std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) {
		return std::nullopt;
	}
	switch (schema->fields[field_id].type) {
		case FieldType::STRING:
		case FieldType::ARRAY:
		case FieldType::BINARY: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<std::string>(field_id, pos, time);
			if (!ok) return std::nullopt;
			return v;
		}
		case FieldType::INT64:
		case FieldType::TIMESTAMP: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<int64_t>(field_id, pos, time);
			if (!ok) return std::nullopt;
			return std::to_string(v);
		}
		case FieldType::INT32: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<int32_t>(field_id, pos, time);
			if (!ok) return std::nullopt;
			return std::to_string(v);
		}
		case FieldType::DOUBLE: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<double>(field_id, pos, time);
			if (!ok) return std::nullopt;
			char buf[64];
			int n = std::snprintf(buf, sizeof(buf), "%.17g", v);
			if (n <= 0) return std::nullopt;
			return std::string(buf, static_cast<size_t>(n));
		}
		case FieldType::BOOL: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<bool>(field_id, pos, time);
			if (!ok) return std::nullopt;
			return std::string(v ? "true" : "false");
		}
		case FieldType::UINT8:
		case FieldType::GROUP: {
			auto [ok, v] = parser.getSpecialPositionFieldValue<uint8_t>(field_id, pos, time);
			if (!ok) return std::nullopt;
			return std::to_string(static_cast<int>(v));
		}
		default:
			return std::nullopt;
	}
}
// 叶子出现位置的逻辑身份（跨层值回填用）：最近非叶子父元素的 pk 路径 +
// 该叶子在同字段兄弟中的序号。叶子本身没有 pk，用二者组合可在追加场景下稳定匹配。
static bool memory_leaf_occurrence_key(const DocumentEntry& e, uint16_t node, std::string& key) {
	if (node >= e.json_field_pool.size() || node >= e.pre.size()) return false;
	uint16_t parent = e.pre[node];
	if (parent >= e.json_field_pool.size()) return false;
	std::vector<uint32_t> pks;
	uint16_t cur = parent;
	while (true) {
		pks.push_back(e.json_field_pool[cur].begin);
		if (cur == 0 || cur >= e.pre.size()) break;
		uint16_t up = e.pre[cur];
		if (up == cur || up >= e.json_field_pool.size()) break;
		cur = up;
	}
	key.clear();
	for (size_t d = 0; d < pks.size(); ++d)
		append_pk_key_component(key, pks[pks.size() - 1 - d]);
	uint32_t ordinal = 0;
	const field_type_t leaf_field = e.json_field_pool[node].field_type_index;
	if (parent < e.json_tree.size()) {
		for (uint16_t c : e.json_tree[parent]) {
			if (c == node) break;
			if (c >= e.json_field_pool.size()) continue;
			const bool child_is_leaf = (c >= e.json_tree.size() || e.json_tree[c].empty());
			if (child_is_leaf && e.json_field_pool[c].field_type_index == leaf_field) ++ordinal;
		}
	}
	append_pk_key_component(key, ordinal);
	return true;
}

// 磁盘版本：对 doc 三元组子树做一次前序 DFS，为目标叶子字段收集
// (列存位置, 逻辑身份) 序列。顺序与旧的扁平扫描一致（= triple/DFS 出现序）。
struct DiskLeafKeyCollector {
	static constexpr size_t TRIPLE_SIZE =
		sizeof(tree_structure_t) + sizeof(field_type_t) +
		sizeof(field_value_pos_in_columnar_data_t);
	const char* raw = nullptr;
	size_t node_count = 0;
	const std::vector<field_type_t>* fields = nullptr;
	std::vector<std::vector<field_value_pos_in_columnar_data_t>>* occ = nullptr;
	std::vector<std::vector<std::string>>* keys = nullptr;
	// 仅对这些字段计算逻辑身份；其余字段只收集出现位置（按位置回填即可）。
	const std::vector<uint8_t>* want_keys = nullptr;
	std::string path;

	size_t visit(size_t idx) {
		const char* p = raw + idx * TRIPLE_SIZE;
		tree_structure_t dfs = util::GetDecodeFixed<tree_structure_t>(p);
		p += sizeof(tree_structure_t);
		field_type_t fid = util::GetDecodeFixed<field_type_t>(p);
		p += sizeof(field_type_t);
		field_value_pos_in_columnar_data_t second =
			util::GetDecodeFixed<field_value_pos_in_columnar_data_t>(p);
		(void)fid;
		if (dfs == 0) return idx + 1; // 独立的叶子（不会作为父节点进入）
		const size_t saved = path.size();
		append_pk_key_component(path, static_cast<uint32_t>(second));
		size_t child = idx + 1;
		// 每个父节点的同字段子节点计数：字段种类很少，用线性小数组避免每节点建哈希表。
		std::vector<std::pair<field_type_t, uint32_t>> child_counts;
		for (tree_structure_t c = 0; c < dfs && child < node_count; ++c) {
			const char* cp = raw + child * TRIPLE_SIZE;
			tree_structure_t cdfs = util::GetDecodeFixed<tree_structure_t>(cp);
			field_type_t cfid = util::GetDecodeFixed<field_type_t>(cp + sizeof(tree_structure_t));
			field_value_pos_in_columnar_data_t csecond = util::GetDecodeFixed<
				field_value_pos_in_columnar_data_t>(cp + sizeof(tree_structure_t) + sizeof(field_type_t));
			uint32_t ordinal = 0;
			bool counted = false;
			for (auto& kv : child_counts) {
				if (kv.first == cfid) { ordinal = kv.second++; counted = true; break; }
			}
			if (!counted) child_counts.emplace_back(cfid, 1);
			if (cdfs == 0) {
				for (size_t s = 0; s < fields->size(); ++s) {
					if ((*fields)[s] != cfid) continue;
					(*occ)[s].push_back(csecond);
					if (!want_keys || (*want_keys)[s]) {
						std::string k = path;
						append_pk_key_component(k, ordinal);
						(*keys)[s].push_back(std::move(k));
					} else {
						(*keys)[s].emplace_back();
					}
				}
				child += 1;
			} else {
				child = visit(child);
			}
		}
		path.resize(saved);
		return child;
	}
};
} // anonymous namespace
// 取单个 doc 多个字段的全部元素值（include-null 元素序），跨层元素级 MVCC 合并。
std::vector<std::vector<std::optional<std::string>>> Transaction::project_doc_fields(
	collection_id_t collection_id, doc_id_t doc_id, const std::vector<field_type_t>& fields)
{
	g_get_doc_fields_raw_calls.fetch_add(1, std::memory_order_relaxed);
	std::vector<std::vector<std::optional<std::string>>> result(fields.size());
	// 与 result 平行的 base 节点下标：仅当某字段跨层出现数不同（说明发生了中段
	// 追加）时才按需计算逻辑身份，处理 null 洞；出现数相同则按位置回填即可。
	std::vector<std::vector<uint32_t>> result_nodes(fields.size());
	// base 来自磁盘层时，其逻辑身份直接由该层的 DFS 收集结果保存。
	std::vector<std::vector<std::string>> result_keys(fields.size());
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema || fields.empty()) return result;
	auto schema = collection->schema;
	bool base_set = false;
	// base 若来自内存版本，需持有其 shared_ptr 以便后续按需计算逻辑身份。
	std::shared_ptr<DocumentEntry> base_keepalive;
	const DocumentEntry* base_entry = nullptr;
	auto fill_from_entry = [&](const std::shared_ptr<DocumentEntry>& entry_ptr) {
		if (!entry_ptr) return;
		const DocumentEntry& e = *entry_ptr;
		for (size_t s = 0; s < fields.size(); ++s) {
			field_type_t f = fields[s];
			if (f >= e.positions_by_field_id.size()) continue;
			for (size_t node : e.positions_by_field_id[f]) {
				if (node >= e.json_field_pool.size()) {
					result[s].push_back(std::nullopt);
					result_nodes[s].push_back(std::numeric_limits<uint32_t>::max());
					continue;
				}
				const auto& t = e.json_field_pool[node];
				if (t.end == NULL_LEAF_END) result[s].push_back(std::nullopt);
				else result[s].push_back(e.read_leaf_value(t));
				result_nodes[s].push_back(node <= std::numeric_limits<uint32_t>::max()
					? static_cast<uint32_t>(node) : std::numeric_limits<uint32_t>::max());
			}
		}
		base_keepalive = entry_ptr;
		base_entry = &e;
		base_set = true;
	};
	// ---------- 1. 内存：active shard → pending shards（新→旧） ----------
	{
		auto mem = collection->get_newest_memory_entry(doc_id, read_epoch);
		if (mem) {
			if (mem->deleted) return result; // 内存墓碑 → 视为不存在
			fill_from_entry(mem);
		}
	}
	if (!base_set && version) {
		std::vector<PendingShardInfo> pendings;
		{
			std::shared_lock<wp_shared_mutex> vl(db->version_mutex);
			pendings = version->GetPendingShards();
		}
		using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
		// pending 按入队顺序 旧→新，倒序遍历即 新→旧
		for (auto rit = pendings.rbegin(); rit != pendings.rend() && !base_set; ++rit) {
			if (rit->collection_id != collection_id || !rit->shard) continue;
			auto& sh = rit->shard;
			std::shared_ptr<DocumentEntry> copy;
			bool tombstone = false;
			{
				std::shared_lock<wp_shared_mutex> lk(sh->mutex);
				typename SkipListType::Accessor acc(sh->doc_id2pool_index);
				auto it = acc.find(std::make_pair(doc_id, static_cast<idx_t>(0)));
				if (it != acc.end()) {
					idx_t cur = it->second;
					while (cur != NONEINDEX && cur < sh->doc_pool.size()) {
						auto& e = sh->doc_pool[cur];
						if (e.timestamp <= read_epoch) {
							if (e.deleted) tombstone = true;
							else copy = std::make_shared<DocumentEntry>(e);
							break;
						}
						cur = e.prev_version;
					}
				}
			}
			if (tombstone) return result; // 内存墓碑 → 视为不存在
			if (copy) fill_from_entry(copy);
		}
	}
	// 提前结束：已有 base 且所有字段没有 null 洞（无需访问磁盘）
	auto no_holes = [&]() {
		if (!base_set) return false;
		for (auto& v : result)
			for (auto& o : v)
				if (!o) return false;
		return true;
	};
	// ---------- 2. 磁盘各层（新→旧）：无 base 则首个命中层为 base，否则仅回填 null 洞 ----------
	static constexpr size_t TRIPLE_SIZE =
		sizeof(tree_structure_t) + sizeof(field_type_t) + sizeof(field_value_pos_in_columnar_data_t);
	VersionIterator iter(version, collection_id, doc_id);
	while (!iter.End() && !no_holes()) {
		auto* file = iter.GetFile();
		bool maybe_present = (file->filter == nullptr) ||
			(doc_id >= file->doc_id_b &&
			 doc_id - file->doc_id_b < file->filter->size() &&
			 (*file->filter)[doc_id - file->doc_id_b]);
		if (maybe_present) {
			DocumentSSTableParser parser(db->ReaderCaches->find(file), db->options, schema);
			time_t del_ts = 0;
			auto [off_b, off_e] = parser.getDocOffset(doc_id, &del_ts);
			if (off_b != std::numeric_limits<doc_offset_t>::max()) {
				if (del_ts != 0) {
					if (!base_set) return result; // 最新命中层即墓碑 → 已删除
					break;                        // 更旧层墓碑：停止回填
				}
				size_t triple_count = off_e - off_b;
				FileReader* rd = parser.getReader();
				if (rd && triple_count > 0) {
					std::string raw;
					raw.resize(triple_count * TRIPLE_SIZE);
					if (rd->fread(raw.data(), raw.size(), static_cast<size_t>(off_b) * TRIPLE_SIZE)) {
						// 收集每个目标字段的 (列存位置, 逻辑身份) 序列。
						std::vector<std::vector<field_value_pos_in_columnar_data_t>> occ(fields.size());
						std::vector<std::vector<std::string>> occ_keys(fields.size());
						// 只有 base 中该字段的出现数与此层不同（= 发生了中段追加）时才需要
						// 逻辑身份；出现数相同则可按位置回填（本更新模型下顺序不变）。
						std::vector<uint8_t> want_keys(fields.size(), 0);
						if (base_set) {
							// 便宜的预扫描：只数各字段的叶子出现数，不构造任何 key。
							std::vector<size_t> layer_counts(fields.size(), 0);
							for (size_t i = 0, pos = 0; i < triple_count; ++i, pos += TRIPLE_SIZE) {
								tree_structure_t dfs = util::GetDecodeFixed<tree_structure_t>(raw.data() + pos);
								if (dfs != 0) continue;
								field_type_t fid = util::GetDecodeFixed<field_type_t>(
									raw.data() + pos + sizeof(tree_structure_t));
								for (size_t s = 0; s < fields.size(); ++s)
									if (fields[s] == fid) ++layer_counts[s];
							}
							for (size_t s = 0; s < fields.size(); ++s)
								want_keys[s] = (layer_counts[s] != result[s].size()) ? 1 : 0;
						}
						DiskLeafKeyCollector collector;
						collector.raw = raw.data();
						collector.node_count = triple_count;
						collector.fields = &fields;
						collector.occ = &occ;
						collector.keys = &occ_keys;
						collector.want_keys = base_set ? &want_keys : nullptr;
						collector.visit(0);
						// 译值 + 合并（base 或按逻辑身份回填 null 洞）
						for (size_t s = 0; s < fields.size(); ++s) {
							std::vector<std::optional<std::string>> layer_vals;
							layer_vals.reserve(occ[s].size());
							for (auto second : occ[s])
								layer_vals.push_back(read_disk_value_as_string(
									parser, schema.get(), fields[s], second, read_epoch));
							if (!base_set) {
								result[s] = std::move(layer_vals);
								result_keys[s] = std::move(occ_keys[s]);
							} else if (!want_keys[s]) {
								// 出现数相同 → 位置对齐即逻辑对齐，沿用快速回填。
								size_t n_fill = std::min(layer_vals.size(), result[s].size());
								for (size_t e = 0; e < n_fill; ++e)
									if (!result[s][e] && layer_vals[e]) result[s][e] = layer_vals[e];
							} else {
								// 出现数不同 → 按逻辑身份回填，避免把中段插入后的其它元素值
								// 填进 base 的 null 洞。needed: key → base 中待填位置。
								std::unordered_map<std::string, std::vector<size_t>> needed;
								for (size_t e = 0; e < result[s].size(); ++e) {
									if (result[s][e]) continue;
									std::string key;
									if (e < result_keys[s].size() && !result_keys[s][e].empty()) {
										key = result_keys[s][e];
									} else if (base_entry && e < result_nodes[s].size() &&
										result_nodes[s][e] != std::numeric_limits<uint32_t>::max()) {
										uint32_t node = result_nodes[s][e];
										if (node <= std::numeric_limits<uint16_t>::max() &&
											memory_leaf_occurrence_key(*base_entry,
												static_cast<uint16_t>(node), key)) {
											// ok
										} else {
											continue;
										}
									} else {
										continue;
									}
									needed[std::move(key)].push_back(e);
								}
								if (needed.empty()) continue;
								for (size_t i = 0; i < layer_vals.size(); ++i) {
									if (!layer_vals[i] || i >= occ_keys[s].size() || occ_keys[s][i].empty())
										continue;
									auto it = needed.find(occ_keys[s][i]);
									if (it == needed.end()) continue;
									for (size_t e : it->second)
										if (!result[s][e]) result[s][e] = layer_vals[i];
								}
							}
						}
						base_set = true;
					}
				}
			}
		}
		iter.next();
	}
	return result;
}

std::map<doc_id_t, std::vector<std::vector<std::optional<std::string>>>>
Transaction::ProjectedElements(collection_id_t collection_id,
	const std::vector<ElementSelection>& selections, const std::vector<field_type_t>& fields)
{
	std::map<doc_id_t, std::vector<std::vector<std::optional<std::string>>>> out;
	for (const auto& selection : selections) {
		auto full = project_doc_fields(collection_id, selection.doc_id, fields);
		if (selection.positions.empty()) {
			out.emplace(selection.doc_id, std::move(full));
			continue;
		}
		std::vector<std::vector<std::optional<std::string>>> projected(fields.size());
		for (size_t f = 0; f < fields.size(); ++f) {
			projected[f].reserve(selection.positions.size());
			for (uint32_t pos : selection.positions) {
				if (pos < full[f].size()) projected[f].push_back(full[f][pos]);
				else projected[f].push_back(std::nullopt);
			}
		}
		out.emplace(selection.doc_id, std::move(projected));
	}
	return out;
}
// 单字段类型化便捷包装
template<typename V>
std::vector<std::optional<V>> Transaction::GetDocFieldValues(
	collection_id_t collection_id, doc_id_t doc_id, field_type_t field_id)
{
	auto raw = project_doc_fields(collection_id, doc_id, {field_id});
	std::vector<std::optional<V>> out;
	out.reserve(raw[0].size());
	for (auto& o : raw[0]) {
		if (!o) {
			out.push_back(std::nullopt);
			continue;
		}
		try {
			out.push_back(string_to_value<V>(*o));
		} catch (...) {
			out.push_back(std::nullopt);
		}
	}
	return out;
}
// ==================== Generic hierarchy-aware batch aggregation ====================
bool HierarchicalGroupKeyLess::operator()(const HierarchicalGroupKey& a,
	const HierarchicalGroupKey& b) const
{
	return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
		[](const HierarchicalValue& x, const HierarchicalValue& y) {
			if (x.index() != y.index()) return x.index() < y.index();
			return std::visit([&](const auto& xv) {
				using V = std::decay_t<decltype(xv)>;
				return xv < std::get<V>(y);
			}, x);
		});
}

namespace {
using HValue = HierarchicalValue;
bool hierarchy_numeric(const HValue& v, double& out) {
	if (auto p = std::get_if<int64_t>(&v)) { out = static_cast<double>(*p); return true; }
	if (auto p = std::get_if<double>(&v)) { out = *p; return true; }
	return false;
}

bool hierarchy_compare(const HValue& actual, ValueFilterType op, const HValue& expected) {
	if (actual.index() == 2 || expected.index() == 2) {
		if (actual.index() != 2 || expected.index() != 2) return false;
		const auto& a = std::get<std::string>(actual);
		const auto& b = std::get<std::string>(expected);
		switch (op) {
		case ValueFilterType::EQUAL: return a == b;
		case ValueFilterType::NOT_EQUAL: return a != b;
		case ValueFilterType::GREATER_THAN: return a > b;
		case ValueFilterType::GREATER_THAN_OR_EQUAL: return a >= b;
		case ValueFilterType::LESS_THAN: return a < b;
		case ValueFilterType::LESS_THAN_OR_EQUAL: return a <= b;
		case ValueFilterType::PREFIX: return a.size() >= b.size() && a.compare(0, b.size(), b) == 0;
		case ValueFilterType::EVEN: return false;
		}
	}
	double a = 0, b = 0;
	if (!hierarchy_numeric(actual, a) || !hierarchy_numeric(expected, b)) return false;
	switch (op) {
	case ValueFilterType::EQUAL: return a == b;
	case ValueFilterType::NOT_EQUAL: return a != b;
	case ValueFilterType::GREATER_THAN: return a > b;
	case ValueFilterType::GREATER_THAN_OR_EQUAL: return a >= b;
	case ValueFilterType::LESS_THAN: return a < b;
	case ValueFilterType::LESS_THAN_OR_EQUAL: return a <= b;
	case ValueFilterType::EVEN: return std::fmod(std::fabs(a), 2.0) < 1e-9;
	default: return false;
	}
}

bool hierarchy_having(double actual, const HierarchicalHaving& h) {
	return hierarchy_compare(actual, h.op, h.value);
}

std::optional<std::string> hierarchy_shift_time(const HValue& v, int64_t seconds) {
	auto s = std::get_if<std::string>(&v);
	if (!s) return std::nullopt;
	std::tm tm{};
	if (s->size() < 19 || !strptime(s->c_str(), "%Y-%m-%d %H:%M:%S", &tm)) return std::nullopt;
	tm.tm_isdst = 0;
	std::time_t t = timegm(&tm);
	t += static_cast<std::time_t>(seconds);
	std::tm out{};
	if (!gmtime_r(&t, &out)) return std::nullopt;
	char buf[32];
	if (std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &out) == 0) return std::nullopt;
	return std::string(buf);
}

template<class ReadValue>
void aggregate_hierarchy_document(const CollectionSchema* schema,
	const HierarchicalAggregatePlan& plan,
	const std::vector<field_type_t>& node_fields,
	const std::vector<int>& parents,
	const std::vector<uint8_t>& leaves,
	ReadValue&& read_value,
	HierarchicalAggregateResult& out)
{
	if (!schema || node_fields.empty()) return;
	std::vector<size_t> rows;
	if (plan.granularity_field_id == ROOT_GRANULARITY) rows.push_back(0);
	else for (size_t i = 0; i < node_fields.size(); ++i)
		if (!leaves[i] && node_fields[i] == plan.granularity_field_id) rows.push_back(i);

	auto in_subtree = [&](size_t node, size_t root) {
		if (plan.granularity_field_id == ROOT_GRANULARITY) return true;
		for (int cur = static_cast<int>(node); cur >= 0; cur = parents[cur])
			if (static_cast<size_t>(cur) == root) return true;
		return false;
	};
	auto schema_descends_from_granularity = [&](field_type_t fid) {
		if (plan.granularity_field_id == ROOT_GRANULARITY) return true;
		size_t cur = fid;
		while (cur != SIZE_MAX && cur < schema->pre.size()) {
			if (cur == plan.granularity_field_id) return true;
			cur = schema->pre[cur];
		}
		return false;
	};
	auto values_for = [&](size_t row, field_type_t fid) {
		std::vector<HValue> values;
		// Prefer values owned by this granularity row.
		for (size_t i = 0; i < node_fields.size(); ++i) if (leaves[i] && node_fields[i] == fid && in_subtree(i, row)) {
			auto v = read_value(i); if (v) values.push_back(std::move(*v));
		}
		if (!values.empty()) return values;
		// A null/missing field owned by the current row must stay null. Do
		// not borrow the same field from a sibling order/orderline. Only
		// ancestor fields and fields in another document-level branch may
		// use the propagation logic below.
		if (schema_descends_from_granularity(fid)) return values;
		// Then resolve an ancestor field (root c_id -> each order, order o_id -> lines).
		for (int cur = static_cast<int>(row); cur >= 0; cur = parents[cur]) {
			if (leaves[cur] && node_fields[cur] == fid) {
				auto v = read_value(static_cast<size_t>(cur)); if (v) values.push_back(std::move(*v));
				return values;
			}
			int p = parents[cur];
			if (p >= 0) for (size_t i = 0; i < node_fields.size(); ++i)
				if (parents[i] == p && leaves[i] && node_fields[i] == fid) {
					auto v = read_value(i); if (v) values.push_back(std::move(*v));
					return values;
				}
		}
		// Document-scoped fields in another root branch (q03 customer address).
		for (size_t i = 0; i < node_fields.size(); ++i) if (leaves[i] && node_fields[i] == fid) {
			auto v = read_value(i); if (v) values.push_back(std::move(*v));
		}
		return values;
	};
	auto occurrences_for = [&](size_t row, field_type_t fid) {
		size_t count = 0;
		for (size_t i = 0; i < node_fields.size(); ++i)
			if (node_fields[i] == fid && in_subtree(i, row)) ++count;
		return count;
	};

	for (size_t row : rows) {
		bool selected = true;
		for (size_t pi = 0; pi < plan.predicates.size() && selected;) {
			const auto& p = plan.predicates[pi];
			auto values = values_for(row, p.field_id);
			// All predicates for one field must be satisfied by one occurrence.
			size_t pj = pi + 1;
			while (pj < plan.predicates.size() && plan.predicates[pj].field_id == p.field_id) ++pj;
			bool match = false;
			for (const auto& v : values) {
				bool this_value = true;
				for (size_t k = pi; k < pj && this_value; ++k) {
					const auto& pred = plan.predicates[k];
					if (!pred.any_prefix.empty()) {
						this_value = false;
						if (auto s = std::get_if<std::string>(&v)) for (const auto& prefix : pred.any_prefix)
							if (s->size() >= prefix.size() && s->compare(0, prefix.size(), prefix) == 0) { this_value = true; break; }
					} else if (!pred.any_value.empty()) {
						const bool in_set = std::any_of(pred.any_value.begin(), pred.any_value.end(),
							[&](const auto& x) { return hierarchy_compare(v, ValueFilterType::EQUAL, x); });
						this_value = pred.op == ValueFilterType::NOT_IN ? !in_set : in_set;
					} else if (pred.compare_field_id != ROOT_GRANULARITY) {
						this_value = false;
						for (const auto& rhs : values_for(row, pred.compare_field_id)) {
							auto shifted = hierarchy_shift_time(rhs, pred.compare_string_time_offset_seconds);
							if (shifted && hierarchy_compare(v, pred.op, HValue{*shifted})) { this_value = true; break; }
						}
					} else {
						this_value = hierarchy_compare(v, pred.op, pred.value);
					}
				}
				if (this_value) { match = true; break; }
			}
			if (!match) selected = false;
			pi = pj;
		}
		if (!selected) continue;
		HierarchicalGroupKey key;
		bool key_ok = true;
		for (const auto& k : plan.keys) {
			auto values = values_for(row, k.field_id);
			if (values.empty()) { key_ok = false; break; }
			HValue v = values.front();
			if (k.prefix_length != 0) {
				auto s = std::get_if<std::string>(&v);
				if (!s || s->empty()) { key_ok = false; break; }
				v = s->substr(0, k.prefix_length);
			}
			key.push_back(std::move(v));
		}
		if (!key_ok) continue;
		auto& bucket = out.groups[key];
		if (bucket.values.empty()) {
			bucket.values.assign(plan.aggregates.size(), 0.0);
			bucket.present.assign(plan.aggregates.size(), 0);
		}
		++bucket.count;
		for (size_t ai = 0; ai < plan.aggregates.size(); ++ai) {
			const auto& a = plan.aggregates[ai];
			if (a.op == GroupAggregateOp::COUNT) {
				// field_id=0 is the historical COUNT(*) sentinel. A non-zero
				// field counts its logical occurrences under the current row; this
				// is required by Q22's COUNT(c_orders) while SUM(c_balance) remains
				// customer-scoped and must not be duplicated per order.
				bucket.values[ai] += a.field_id == 0
					? 1.0 : static_cast<double>(occurrences_for(row, a.field_id));
				bucket.present[ai] = 1;
				continue;
			}
			for (const auto& value : values_for(row, a.field_id)) {
				double number = 0; if (!hierarchy_numeric(value, number)) continue;
				if (a.op == GroupAggregateOp::SUM) bucket.values[ai] += number;
				else if (a.op == GroupAggregateOp::MIN && (!bucket.present[ai] || number < bucket.values[ai])) bucket.values[ai] = number;
				else if (a.op == GroupAggregateOp::MAX && (!bucket.present[ai] || number > bucket.values[ai])) bucket.values[ai] = number;
				bucket.present[ai] = 1;
			}
		}
	}
}
} // namespace

HierarchicalAggregateResult Transaction::HierarchicalAggregate(
	collection_id_t collection_id, const HierarchicalAggregatePlan& plan)
{
	HierarchicalAggregateResult out;
	std::ofstream debug_rows;
	std::unordered_set<int64_t> debug_cids;
	if (const char* cids = std::getenv("BLEND_DEBUG_HIERARCHY_CIDS"); cids && *cids) {
		std::stringstream ss(cids);
		std::string token;
		while (std::getline(ss, token, ',')) {
			try { if (!token.empty()) debug_cids.insert(std::stoll(token)); }
			catch (...) {}
		}
	}
	uint64_t debug_sequence = 0;
	if (const char* path = std::getenv("BLEND_DEBUG_HIERARCHY_ROWS"); path && *path) {
		static std::atomic<uint64_t> next_debug_sequence{0};
		debug_sequence = next_debug_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
		debug_rows.open(path, std::ios::out | std::ios::app);
		if (debug_rows) debug_rows << "# begin\t" << debug_sequence << '\n';
	}
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema || !version) return out;
	auto schema = collection->schema;
	std::unordered_map<doc_id_t, int64_t> debug_doc_cids;
	if (!debug_cids.empty()) {
		for (int64_t cid : debug_cids) {
			doc_id_t did = collection->find_doc_id_by_primary_key(std::to_string(cid));
			if (did != 0) debug_doc_cids.emplace(did, cid);
		}
	}
	auto valid_field = [&](field_type_t f) { return f < schema->fields.size(); };
	if (plan.granularity_field_id != ROOT_GRANULARITY && !valid_field(plan.granularity_field_id)) return out;
	for (const auto& p : plan.predicates) if (!valid_field(p.field_id)) return out;
	for (const auto& k : plan.keys) if (!valid_field(k.field_id)) return out;
	for (const auto& a : plan.aggregates) if (a.op != GroupAggregateOp::COUNT && !valid_field(a.field_id)) return out;

	struct VisibleSource { FileMetaData* file = nullptr; idx_t level = 0; idx_t file_id = 0; bool tombstone = false; };
	std::unordered_map<doc_id_t, VisibleSource> visible;
	std::map<doc_id_t, std::shared_ptr<DocumentEntry>> memory_entries;
	using SkipListType = folly::ConcurrentSkipList<std::pair<doc_id_t, idx_t>, DocumentIdComparator>;
	auto collect_memory = [&](const std::shared_ptr<DocumentShard>& shard) {
		if (!shard) return;
		std::shared_lock<wp_shared_mutex> lk(shard->mutex);
		SkipListType::Accessor acc(shard->doc_id2pool_index);
		for (auto it = acc.begin(); it != acc.end(); ++it) {
			doc_id_t did = it->first;
				idx_t cur = it->second;
				while (cur != NONEINDEX && cur < shard->doc_pool.size()) {
					const auto& candidate = shard->doc_pool[cur];
					if (candidate.timestamp <= read_epoch) {
						auto old = memory_entries.find(did);
						if (old == memory_entries.end() || candidate.timestamp > old->second->timestamp)
							memory_entries[did] = std::make_shared<DocumentEntry>(candidate);
						break;
					}
					cur = candidate.prev_version;
				}
		}
	};
	collect_memory(collection->get_active_shard());
	Version* current_version = db->GetCurrentVersion();
	std::vector<PendingShardInfo> pending_snapshot;
	{
		std::shared_lock<wp_shared_mutex> lk(db->version_mutex);
		pending_snapshot = (current_version ? current_version : version)->GetPendingShards();
	}
	for (const auto& p : pending_snapshot) if (p.collection_id == collection_id) collect_memory(p.shard);
	for (const auto& [did, entry] : memory_entries) {
		if (entry) visible[did] = {nullptr, 0, 0, entry->deleted};
	}
	if (collection_id < version->FileIndex.size()) {
		for (idx_t level = 0; level < version->FileIndex[collection_id].size(); ++level) {
			for (auto* file : version->FileIndex[collection_id][level]) {
				if (!file) continue;
				DocumentSSTableParser parser(db->ReaderCaches->find(file), db->options, schema);
				++out.sstable_passes;
				while (parser.getNextDocMsg()) {
					doc_id_t did = parser.getNowDocId();
					VisibleSource candidate{file, level, file->file_id, parser.getNowDocDeleteTs() != 0};
					auto newer = [&](const VisibleSource& old) { return level < old.level || (level == old.level && file->file_id > old.file_id); };
					auto [it, inserted] = visible.try_emplace(did, candidate);
					if (!inserted && it->second.file && newer(it->second)) it->second = candidate;
					if (auto debug = debug_doc_cids.find(did); debug != debug_doc_cids.end()) {
						const auto current = visible.find(did);
						std::cerr << "[hier-source] cid=" << debug->second << " did=" << did
							<< " candidate=" << file->file_name << " level=" << level
							<< " file_id=" << file->file_id << " tombstone=" << candidate.tombstone;
						if (current != visible.end()) {
							std::cerr << " selected="
								<< (current->second.file ? current->second.file->file_name : "memory")
								<< " selected_level=" << current->second.level
								<< " selected_file_id=" << current->second.file_id
								<< " selected_tombstone=" << current->second.tombstone;
						}
						std::cerr << '\n';
					}
				}
			}
		}
	}
	for (const auto& [did, source] : visible) if (source.tombstone) ++out.tombstone_doc_count;
	// Aggregate only documents whose visible version is unambiguous. A
	// query-specific sequential pass is required even when the layer map came
	// from the cache, because predicates, grouping keys, and aggregates differ.
	if (collection_id < version->FileIndex.size()) {
		for (auto& level : version->FileIndex[collection_id]) for (auto* file : level) {
			if (!file) continue;
			DocumentSSTableParser parser(db->ReaderCaches->find(file), db->options, schema);
			const bool document_granularity = plan.granularity_field_id == ROOT_GRANULARITY;
			std::vector<field_type_t> fields;
			std::vector<int> parents;
			std::vector<uint8_t> leaves;
			std::vector<std::pair<size_t, size_t>> stack;
			while (parser.getNextDocMsg()) {
				doc_id_t did = parser.getNowDocId();
				auto selected = visible.find(did);
					if (selected == visible.end() || selected->second.file != file || selected->second.tombstone) {
					auto debug = debug_doc_cids.find(did);
					if (debug != debug_doc_cids.end()) {
						std::cerr << "[hier-skip] cid=" << debug->second << " did=" << did
							<< " scan_file=" << file->file_name << " level="
							<< (&level - &version->FileIndex[collection_id][0])
							<< " reason="
							<< (selected == visible.end() ? "not-visible" :
								selected->second.tombstone ? "tombstone" : "different-file")
							<< " selected_file="
								<< (selected != visible.end() && selected->second.file ? selected->second.file->file_name : "memory")
								<< '\n';
						}
						// Keep the SSTable DFS stream aligned even when this physical
						// version is shadowed by a newer memory/L0 version. Decoding
						// the skipped tree is unnecessary; advance by its doc_offset range.
						if (!parser.skipNextDocTreeStructure()) break;
						continue;
				}
				if (!parser.getNextDocTreeStructure()) continue;
				const auto& md = parser.getNowDocMetadata();
				const auto& dfs = parser.getNowDocTreeStructure();
				fields.resize(md.size());
				leaves.resize(md.size());
				if (!document_granularity) {
					parents.assign(md.size(), -1);
					stack.clear();
				}
				for (size_t i = 0; i < md.size(); ++i) {
					fields[i] = md[i].first;
					leaves[i] = dfs[i] == 0;
					if (document_granularity) continue;
					while (!stack.empty() && stack.back().second == 0) stack.pop_back();
					if (!stack.empty()) {
						parents[i] = static_cast<int>(stack.back().first);
						--stack.back().second;
					}
					if (dfs[i] != 0) stack.emplace_back(i, static_cast<size_t>(dfs[i]));
				}
					auto read = [&](size_t node) -> std::optional<HValue> {
					if (node >= md.size() || !leaves[node]) return std::nullopt;
					auto pos = md[node].second;
					if (pos == std::numeric_limits<field_value_pos_in_columnar_data_t>::max()) return std::nullopt;
					switch (schema->fields[md[node].first].type) {
					case FieldType::DOUBLE: { auto v=parser.getSpecialPositionFieldValue<double>(md[node].first,pos,read_epoch); if(v.first)return v.second; break; }
					case FieldType::STRING: case FieldType::ARRAY: case FieldType::BINARY: { auto v=parser.getSpecialPositionFieldValue<std::string>(md[node].first,pos,read_epoch); if(v.first)return v.second; break; }
					case FieldType::INT32: { auto v=parser.getSpecialPositionFieldValue<int32_t>(md[node].first,pos,read_epoch); if(v.first)return static_cast<int64_t>(v.second); break; }
					default: { auto v=parser.getSpecialPositionFieldValue<int64_t>(md[node].first,pos,read_epoch); if(v.first)return v.second; break; }
					}
						return std::nullopt;
					};
					if (!debug_cids.empty()) {
						int64_t debug_primary_key = 0;
						for (size_t i = 0; i < fields.size(); ++i) {
							if (!leaves[i] || fields[i] != 0) continue;
							auto value = read(i);
							if (value) if (auto p = std::get_if<int64_t>(&*value)) debug_primary_key = *p;
							break;
						}
						const auto debug_doc = debug_doc_cids.find(did);
						if (debug_doc != debug_doc_cids.end() || debug_cids.count(debug_primary_key)) {
							auto print_values = [&](field_type_t fid) {
								std::cerr << " [f" << fid << ":";
								bool first = true;
								for (size_t i = 0; i < fields.size(); ++i) if (leaves[i] && fields[i] == fid) {
									auto value = read(i);
									if (!first) std::cerr << ',';
									first = false;
									if (!value) std::cerr << "null";
									else if (auto p = std::get_if<int64_t>(&*value)) std::cerr << *p;
									else if (auto p = std::get_if<double>(&*value)) std::cerr << *p;
									else if (auto p = std::get_if<std::string>(&*value)) std::cerr << *p;
									else std::cerr << "other";
								}
								std::cerr << ']';
							};
							std::cerr << "[hier-debug] did=" << did << " cid=" << debug_primary_key;
							if (debug_doc != debug_doc_cids.end())
								std::cerr << " expected_cid=" << debug_doc->second;
							std::cerr
								<< " file=" << (selected->second.file ? selected->second.file->file_name : "null")
								<< " level=" << selected->second.level;
							print_values(4); print_values(19); print_values(24);
							std::cerr << '\n';
						}
					}
					std::vector<double> before;
					uint64_t before_rows = 0;
					if (debug_rows) {
						before.assign(plan.aggregates.size(), 0.0);
						for (const auto& [key, bucket] : out.groups) {
							(void)key;
							before_rows += bucket.count;
							for (size_t ai = 0; ai < before.size() && ai < bucket.values.size(); ++ai)
								before[ai] += bucket.values[ai];
						}
					}
					aggregate_hierarchy_document(schema.get(), plan, fields, parents, leaves, read, out);
					if (debug_rows) {
						int64_t debug_primary_key = 0;
						for (size_t i = 0; i < fields.size(); ++i) {
							if (!leaves[i] || fields[i] != 0) continue;
							auto value = read(i);
							if (value) {
								if (auto p = std::get_if<int64_t>(&*value)) debug_primary_key = *p;
							}
							break;
						}
						uint64_t after_rows = 0;
						std::vector<double> after(plan.aggregates.size(), 0.0);
						for (const auto& [key, bucket] : out.groups) {
							(void)key;
							after_rows += bucket.count;
							for (size_t ai = 0; ai < after.size() && ai < bucket.values.size(); ++ai)
								after[ai] += bucket.values[ai];
						}
						if (after_rows != before_rows) {
							debug_rows << did << '\t' << debug_primary_key << '\t' << "disk" << '\t' << selected->second.level
								<< '\t' << selected->second.file_id << '\t' << (after_rows - before_rows);
							for (size_t ai = 0; ai < after.size(); ++ai)
								debug_rows << '\t' << std::setprecision(17) << (after[ai] - before[ai]);
							debug_rows << '\n';
						}
					}
				}
		}
	}
	// Memory entries are complete trees; aggregate them directly. This keeps
	// the mixed path on the same logical-document stream and never calls the
	// per-document raw-column fallback.
	for (const auto& [did, entry] : memory_entries) {
		if (!entry || entry->deleted) continue;
		// UpdateDocument writes a complete, business-key-aligned merged entry.
		// Never refill null leaves by global field occurrence: that loses the
		// enclosing GROUPARRAY identity and can attach sibling values.
		const auto& use_entry = *entry;
		std::vector<field_type_t> fields(entry->json_field_pool.size());
		std::vector<int> parents(use_entry.json_field_pool.size(), -1);
		std::vector<uint8_t> leaves(use_entry.json_field_pool.size(), 0);
		fields.resize(use_entry.json_field_pool.size());
		for (size_t i=0;i<fields.size();++i) { fields[i]=use_entry.json_field_pool[i].field_type_index; if(i<use_entry.pre.size()&&use_entry.pre[i]!=static_cast<uint16_t>(-1)) parents[i]=use_entry.pre[i]; leaves[i]=i>=use_entry.json_tree.size()||use_entry.json_tree[i].empty(); }
		auto read = [&](size_t node)->std::optional<HValue> {
			if(node>=fields.size()||!leaves[node]) return std::nullopt; const auto& n=use_entry.json_field_pool[node]; if(n.end==NULL_LEAF_END) return std::nullopt; auto raw=use_entry.read_leaf_value(n); try { switch(schema->fields[n.field_type_index].type){case FieldType::DOUBLE:return std::stod(raw); case FieldType::STRING:case FieldType::ARRAY:case FieldType::BINARY:return raw; default:return static_cast<int64_t>(std::stoll(raw));} } catch(...) { return std::nullopt; }
		};
		std::vector<double> before;
		uint64_t before_rows = 0;
		if (debug_rows) {
			before.assign(plan.aggregates.size(), 0.0);
			for (const auto& [key, bucket] : out.groups) {
				(void)key;
				before_rows += bucket.count;
				for (size_t ai = 0; ai < before.size() && ai < bucket.values.size(); ++ai)
					before[ai] += bucket.values[ai];
			}
		}
		aggregate_hierarchy_document(schema.get(), plan, fields, parents, leaves, read, out);
		if (debug_rows) {
			int64_t debug_primary_key = 0;
			for (size_t i = 0; i < fields.size(); ++i) {
				if (!leaves[i] || fields[i] != 0) continue;
				auto value = read(i);
				if (value) {
					if (auto p = std::get_if<int64_t>(&*value)) debug_primary_key = *p;
				}
				break;
			}
			uint64_t after_rows = 0;
			std::vector<double> after(plan.aggregates.size(), 0.0);
			for (const auto& [key, bucket] : out.groups) {
				(void)key;
				after_rows += bucket.count;
				for (size_t ai = 0; ai < after.size() && ai < bucket.values.size(); ++ai)
					after[ai] += bucket.values[ai];
			}
			if (after_rows != before_rows) {
				debug_rows << did << '\t' << debug_primary_key << '\t' << "memory\t0\t0\t" << (after_rows - before_rows);
				for (size_t ai = 0; ai < after.size(); ++ai)
					debug_rows << '\t' << std::setprecision(17) << (after[ai] - before[ai]);
				debug_rows << '\n';
			}
		}
	}
	if (debug_rows) debug_rows << "# end\t" << debug_sequence << '\n';
	if (plan.having) for (auto it = out.groups.begin(); it != out.groups.end();) {
		auto i = plan.having->aggregate_index;
		if (i >= it->second.values.size() || !it->second.present[i] || !hierarchy_having(it->second.values[i], *plan.having)) it = out.groups.erase(it);
		else ++it;
	}
	return out;
}

HierarchicalAggregateResult Transaction::ExecuteBitmapChain(
	collection_id_t collection_id, const HierarchicalAggregatePlan& plan)
{
	// The hierarchy executor is the canonical engine-side implementation.  It
	// retains element ownership and MVCC visibility while consuming columns in
	// batches; this wrapper is the stable chain-execution contract used by
	// query drivers and leaves room for shard-specific bitmap materialization.
	return HierarchicalAggregate(collection_id, plan);
}

// ==================== Stage 2: engine-side GROUP BY ====================
	template<typename T>
	BitmapXYState Transaction::StartBitmapFilter(collection_id_t collection_id,
		field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x)
{
	BitmapXYState state;
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema) return state;
	auto result = run_x_to_y_pipeline<T>(collection.get(), field_id_x, field_id_y, filter_x);
	state.field_id = field_id_y;
	state.memory = std::move(result.first);
	state.disk = std::move(result.second);
	state.context = std::make_shared<BitmapExecutionContext>();
	state.expression_id = state.context->new_expression();
		state.initialized = true;
		if (std::getenv("BLEND_DEBUG_Q01_STAGES")) {
			auto dbg = AggregateBitmapField(collection_id, state);
			std::cerr << "[q01-stage] after delivery->ol_number before ol_number filter count="
				<< dbg.count << " sum=" << dbg.sum << "\n";
		}
		return state;
	}

	template<typename TX, typename TY>
	BitmapXYState Transaction::StartBitmapFilterWithYFilter(
		collection_id_t collection_id, field_type_t field_id_x,
		ValueFilter<TX> filter_x, field_type_t field_id_y,
		ValueFilter<TY> filter_y)
	{
		BitmapXYState state = StartBitmapFilter<TX>(
			collection_id, field_id_x, field_id_y, filter_x);
		if (!state.initialized) return {};

		// Filter only the already projected Y nodes. This preserves the LCA
		// correspondence established by the first operator and does not reread
		// or re-filter X.
		const auto& ids = state.memory.doc_ids[0];
		const auto& shards = state.memory.doc_shards[0];
		const auto& ranges = state.memory.xy_index_ranges[0];
		std::vector<uint16_t> kept_nodes;
		std::vector<size_t> kept_ranges;
		kept_ranges.reserve(ranges.size());
		size_t begin = 0;
		for (size_t i = 0; i < ids.size() && i < ranges.size(); ++i) {
			size_t end = ranges[i];
			DocumentShard* shard = i < shards.size() ? shards[i] : nullptr;
			if (shard) {
				std::shared_lock<wp_shared_mutex> lk(shard->mutex);
				idx_t pool = ids[i].second;
				if (pool < shard->doc_pool.size()) {
					const auto& entry = shard->doc_pool[pool];
					for (size_t j = begin; j < end; ++j) {
						uint16_t node = state.memory.xy_index_in_json_field_pool[j];
						if (node >= entry.json_field_pool.size()) continue;
						const auto& n = entry.json_field_pool[node];
						if (n.end == NULL_LEAF_END) continue;
						const auto raw = entry.read_leaf_value(n);
						bool keep = false;
						try {
							if constexpr (std::is_same_v<TY, std::string>)
								keep = filter_y.is_filter(raw);
							else if constexpr (std::is_floating_point_v<TY>)
								keep = filter_y.is_filter(static_cast<TY>(std::stod(raw)));
							else
								keep = filter_y.is_filter(static_cast<TY>(std::stoll(raw)));
						} catch (...) { keep = false; }
						if (keep) kept_nodes.push_back(node);
					}
				}
			}
			kept_ranges.push_back(kept_nodes.size());
			begin = end;
		}
		state.memory.xy_index_in_json_field_pool = std::move(kept_nodes);
		state.memory.xy_index_ranges[0] = std::move(kept_ranges);
		for (auto& R : state.disk) {
			for (size_t j = 0; j < R.parsers.size() && j < R.bitmap_xy.size(); ++j)
				R.parsers[j]->filter_columnar_data_by_bitmap(
					field_id_y, R.bitmap_xy[j], filter_y, read_epoch);
		}
		state.expression_id = state.context->new_expression();
		return state;
	}

	template<typename T>
	BitmapXYState Transaction::ContinueBitmapFilter(collection_id_t collection_id,
	BitmapXYState state, field_type_t field_id_y, ValueFilter<T> filter_x)
{
	if (!state.initialized) return {};
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema) return {};
	// A predicate on the already selected field is an in-place bitmap filter,
	// not a degenerate leaf LCA traversal.  This is the important Q01 case:
	// ol_delivery_d -> LCA -> ol_number, then filter ol_number once before
	// forking the state to quantity/amount/order.
	if (state.field_id == field_id_y) {
		std::unique_ptr<QueryStageTimer> stage_inplace;
		if (g_query_stage_profile)
			stage_inplace = std::make_unique<QueryStageTimer>("inplace_y_filter");
		const auto& ids = state.memory.doc_ids[0];
		const auto& shards = state.memory.doc_shards[0];
		const auto& ranges = state.memory.xy_index_ranges[0];
		std::vector<uint16_t> kept_nodes;
		std::vector<size_t> kept_ranges;
		kept_ranges.reserve(ranges.size());
		size_t begin = 0;
		for (size_t i = 0; i < ids.size() && i < ranges.size(); ++i) {
			size_t end = ranges[i];
			DocumentShard* shard = i < shards.size() ? shards[i] : nullptr;
			if (shard) {
				std::shared_lock<wp_shared_mutex> lk(shard->mutex);
				idx_t pool = ids[i].second;
				if (pool < shard->doc_pool.size()) {
					const auto& entry = shard->doc_pool[pool];
					for (size_t j = begin; j < end; ++j) {
						uint16_t node = state.memory.xy_index_in_json_field_pool[j];
						if (node >= entry.json_field_pool.size()) continue;
						const auto& n = entry.json_field_pool[node];
						if (n.end == NULL_LEAF_END) continue;
						std::string raw = entry.read_leaf_value(n);
						bool ok = false;
						try {
							if constexpr (std::is_same_v<T, std::string>) ok = filter_x.is_filter(raw);
							else if constexpr (std::is_floating_point_v<T>) ok = filter_x.is_filter(static_cast<T>(std::stod(raw)));
							else ok = filter_x.is_filter(static_cast<T>(std::stoll(raw)));
						} catch (...) { ok = false; }
						if (ok) kept_nodes.push_back(node);
					}
				}
			}
			kept_ranges.push_back(kept_nodes.size());
			begin = end;
		}
		state.memory.xy_index_in_json_field_pool = std::move(kept_nodes);
		state.memory.xy_index_ranges[0] = std::move(kept_ranges);
		for (auto& R : state.disk) for (size_t j = 0; j < R.parsers.size(); ++j)
			R.parsers[j]->filter_columnar_data_by_bitmap(state.field_id, R.bitmap_xy[j], filter_x, read_epoch);
		// X_filter with X==Y is only the leaf filtering sub-operation. The
	// caller's next ProjectBitmap supplies the actual destination Y and thus
	// the real LCA (for Q01: ol_number -> o_orderline -> quantity/amount).
		stage_inplace.reset();
		if (!state.context) state.context = std::make_shared<BitmapExecutionContext>();
		state.expression_id = state.context->new_expression();
		return state;
	}
	auto result = filter_from_x_to_y<T>(collection.get(), state.field_id, field_id_y,
		filter_x, state.disk, state.memory, read_epoch, true);
	state.field_id = field_id_y;
	state.memory = std::move(result.first);
	state.disk = std::move(result.second);
	if (!state.context) state.context = std::make_shared<BitmapExecutionContext>();
	state.expression_id = state.context->new_expression();
	return state;
}

BitmapXYState Transaction::ProjectBitmap(collection_id_t collection_id,
	BitmapXYState state, field_type_t field_id_y)
{
	if (!state.initialized) return {};
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema) return {};
	if (!state.context) state.context = std::make_shared<BitmapExecutionContext>();
	if (state.expression_id == 0) state.expression_id = state.context->new_expression();
	const BitmapExprId input_expression_id = state.expression_id;
	ValueFilter<int64_t> unused{ValueFilterType::EQUAL, 0};
	auto result = filter_from_x_to_y<int64_t>(collection.get(), state.field_id, field_id_y,
		unused, state.disk, state.memory, read_epoch, false, true,
		state.context, input_expression_id);
	state.field_id = field_id_y;
	state.memory = std::move(result.first);
	state.disk = std::move(result.second);
	state.expression_id = state.context->new_expression();
	return state;
}

	DocumentSSTableParser::BitmapAggregateResult Transaction::AggregateBitmapField(
		collection_id_t collection_id, field_type_t field_id,
		const MemoryXYNodeInfo& memory_result,
		const std::vector<DiskXYResult>& disk_result)
	{
		DocumentSSTableParser::BitmapAggregateResult out;
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection || !collection->schema) return out;
		auto schema = collection->schema;
		// A document may be present in both a newer update SSTable and an older
		// baseline SSTable.  The bitmap synchronization step ORs their selected
		// element bits, but summing each physical bitmap independently would count
		// the same logical element more than once.  Materialize numeric values by
		// (doc_id, include-null element position), which is the same logical key
		// used by CountBitmapElements(), and only add the first occurrence.
		const FieldType aggregate_type = schema->fields[field_id].type;
		const bool numeric = aggregate_type != FieldType::STRING &&
			aggregate_type != FieldType::ARRAY &&
			aggregate_type != FieldType::BINARY;
		if (numeric) {
			std::unordered_map<doc_id_t, std::unordered_map<uint32_t, double>> seen;
			auto add_value = [&](doc_id_t doc_id, uint32_t position, double value) {
				auto& values = seen[doc_id];
				if (values.emplace(position, value).second) {
					++out.count;
					out.sum += value;
				}
			};
			auto add_memory = [&]() {
				const auto& ids = memory_result.doc_ids[0];
				const auto& shards = memory_result.doc_shards[0];
				const auto& ranges = memory_result.xy_index_ranges[0];
				size_t begin = 0;
				for (size_t i = 0; i < ids.size() && i < ranges.size(); ++i) {
					size_t end = ranges[i];
					if (i < shards.size() && shards[i] && end > begin) {
						std::shared_lock<wp_shared_mutex> lk(shards[i]->mutex);
						idx_t pool = ids[i].second;
						if (pool < shards[i]->doc_pool.size()) {
							const auto& entry = shards[i]->doc_pool[pool];
							if (field_id < entry.positions_by_field_id.size()) {
								const auto& positions = entry.positions_by_field_id[field_id];
								for (size_t p = begin; p < end; ++p) {
									uint16_t node = memory_result.xy_index_in_json_field_pool[p];
									auto it = std::lower_bound(positions.begin(), positions.end(), static_cast<size_t>(node));
									if (it == positions.end() || *it != static_cast<size_t>(node)) continue;
									if (node >= entry.json_field_pool.size()) continue;
									const auto& n = entry.json_field_pool[node];
									if (n.end == NULL_LEAF_END) continue;
									try {
										add_value(ids[i].first, static_cast<uint32_t>(it - positions.begin()),
											std::stod(entry.read_leaf_value(n)));
									} catch (...) {}
								}
							}
						}
					}
					begin = end;
				}
			};
			auto add_disk = [&](const DiskXYResult& R, size_t j) {
				if (!R.parsers[j]) return;
				auto parser = R.parsers[j];
				size_t n = parser->getFieldTypeIncludeNullCount(field_id);
				size_t compact_n = parser->getFieldTypeCount(field_id);
				if (n == 0 || compact_n == 0) return;
				std::vector<uint64_t> to_root, null_mask;
				parser->get_to_root_mask_for_field_id(field_id, to_root);
				parser->get_all_null_mask_for_field_id(field_id, null_mask);
				std::vector<size_t> boundaries{0};
				for (size_t p = 0; p < n; ++p)
					if (sync_get_bit(to_root, n, p)) boundaries.push_back(p + 1);
				const size_t doc_count = parser->getDocCount();
				if (boundaries.size() != doc_count + 1) return;
				FileReader* rd = parser->getReader();
				if (!rd) return;
				rd->AddRef();
				DocumentSSTableParser tmp(rd, db->options, collection->schema);
				size_t compact_pos = 0;
				for (size_t d = 0; d < doc_count; ++d) {
					if (!tmp.getNextDocMsg()) break;
					doc_id_t doc_id = tmp.getNowDocId();
					for (size_t p = boundaries[d]; p < boundaries[d + 1]; ++p) {
						if (!sync_get_bit(null_mask, n, p)) continue;
						const bool selected = sync_get_bit(R.bitmap_xy[j], compact_n, compact_pos);
						if (selected) {
							const uint32_t local_pos = static_cast<uint32_t>(p - boundaries[d]);
							// Avoid an expensive columnar read when an older/newer
							// physical copy of this logical element was already seen.
							if (!seen[doc_id].count(local_pos)) {
								try {
									double value = 0.0;
									switch (aggregate_type) {
									case FieldType::DOUBLE: {
										auto [ok, v] = parser->getSpecialPositionFieldValue<double>(field_id, compact_pos, read_epoch);
										if (!ok) break; value = v; add_value(doc_id, local_pos, value); break;
									}
									case FieldType::INT32: {
										auto [ok, v] = parser->getSpecialPositionFieldValue<int32_t>(field_id, compact_pos, read_epoch);
										if (!ok) break; value = v; add_value(doc_id, local_pos, value); break;
									}
									case FieldType::UINT8:
									case FieldType::BOOL: {
										auto [ok, v] = parser->getSpecialPositionFieldValue<uint8_t>(field_id, compact_pos, read_epoch);
										if (!ok) break; value = v; add_value(doc_id, local_pos, value); break;
									}
									default: {
										auto [ok, v] = parser->getSpecialPositionFieldValue<int64_t>(field_id, compact_pos, read_epoch);
										if (!ok) break; value = static_cast<double>(v); add_value(doc_id, local_pos, value); break;
									}
								}
							} catch (...) {}
							}
						}
						++compact_pos;
					}
				}
			};
			std::unique_ptr<QueryStageTimer> stage_aggregate_memory;
			if (g_query_stage_profile)
				stage_aggregate_memory = std::make_unique<QueryStageTimer>("aggregate_memory_values");
			add_memory();
			stage_aggregate_memory.reset();
			std::unique_ptr<QueryStageTimer> stage_aggregate_disk;
			if (g_query_stage_profile)
				stage_aggregate_disk = std::make_unique<QueryStageTimer>("aggregate_disk_values");
			for (const auto& R : disk_result)
				for (size_t j = 0; j < R.parsers.size() && j < R.bitmap_xy.size(); ++j)
					add_disk(R, j);
			stage_aggregate_disk.reset();
			return out;
		}
		// Memory bitmap result: xy_index_in_json_field_pool contains exactly the
	// selected leaf nodes, so read only those nodes from their owning shard.
	std::unique_ptr<QueryStageTimer> stage_aggregate_memory;
	if (g_query_stage_profile)
		stage_aggregate_memory = std::make_unique<QueryStageTimer>("aggregate_memory_values");
	const auto& ids = memory_result.doc_ids[0];
	const auto& shards = memory_result.doc_shards[0];
	const auto& ranges = memory_result.xy_index_ranges[0];
	size_t begin = 0;
	for (size_t i = 0; i < ids.size() && i < ranges.size(); ++i) {
		size_t end = ranges[i];
		if (i < shards.size() && shards[i] && end > begin) {
			std::shared_lock<wp_shared_mutex> lk(shards[i]->mutex);
			idx_t pool = ids[i].second;
			if (pool < shards[i]->doc_pool.size()) {
				const auto& e = shards[i]->doc_pool[pool];
				for (size_t p = begin; p < end; ++p) {
					uint16_t node = memory_result.xy_index_in_json_field_pool[p];
					if (node >= e.json_field_pool.size()) continue;
					const auto& n = e.json_field_pool[node];
					if (n.field_type_index != field_id || n.end == NULL_LEAF_END) continue;
					try {
						if (schema->fields[field_id].type == FieldType::DOUBLE) out.sum += std::stod(e.read_leaf_value(n));
						else if (schema->fields[field_id].type != FieldType::STRING && schema->fields[field_id].type != FieldType::ARRAY && schema->fields[field_id].type != FieldType::BINARY) out.sum += std::stod(e.read_leaf_value(n));
						++out.count;
					} catch (...) {}
				}
			}
		}
		begin = end;
	}
	stage_aggregate_memory.reset();
	std::unique_ptr<QueryStageTimer> stage_aggregate_disk;
	if (g_query_stage_profile)
		stage_aggregate_disk = std::make_unique<QueryStageTimer>("aggregate_disk_values");
	for (const auto& R : disk_result) {
		for (size_t j = 0; j < R.parsers.size() && j < R.bitmap_xy.size(); ++j) {
			if (!R.parsers[j]) continue;
			FieldType type = schema->fields[field_id].type;
			if (type == FieldType::DOUBLE) {
				auto v = R.parsers[j]->aggregate_columnar_bitmap<double>(field_id, R.bitmap_xy[j], read_epoch);
				out.count += v.count; out.sum += v.sum;
			} else if (type == FieldType::STRING || type == FieldType::ARRAY || type == FieldType::BINARY) {
				auto v = R.parsers[j]->aggregate_columnar_bitmap<std::string>(field_id, R.bitmap_xy[j], read_epoch);
				out.count += v.count;
			} else {
				auto v = R.parsers[j]->aggregate_columnar_bitmap<int64_t>(field_id, R.bitmap_xy[j], read_epoch);
				out.count += v.count; out.sum += v.sum;
			}
		}
	}
	stage_aggregate_disk.reset();
	return out;
}

DocumentSSTableParser::BitmapAggregateResult Transaction::AggregateBitmapField(
	collection_id_t collection_id, const BitmapXYState& state)
{
	if (!state.initialized) return {};
	return AggregateBitmapField(collection_id, state.field_id, state.memory, state.disk);
}

uint64_t Transaction::CountBitmapElements(collection_id_t collection_id,
	const BitmapXYState& state)
{
	std::unique_ptr<QueryStageTimer> stage_count;
	if (g_query_stage_profile)
		stage_count = std::make_unique<QueryStageTimer>("count_bitmap");
	if (!state.initialized) return 0;
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema ||
		state.field_id >= collection->schema->fields.size()) return 0;

	// Materialize the logical parent bitmap by doc. The same
	// (doc_id, element position) may be present in an update SSTable and its
	// base SSTable after layer synchronization; OR-ing into this bitmap makes
	// it one logical bit, after which the result is exactly popcount(bitmap).
	std::unordered_map<doc_id_t, std::vector<uint64_t>> selected;
	const field_type_t field_id = state.field_id;
	auto set_selected = [&](doc_id_t doc_id, uint32_t position) {
		auto& bitmap = selected[doc_id];
		size_t word = static_cast<size_t>(position) / 64;
		size_t bit = static_cast<size_t>(position) % 64;
		if (bitmap.size() <= word) bitmap.resize(word + 1, 0);
		bitmap[word] |= (uint64_t{1} << bit);
	};

	// Memory selection stores JSON field-pool node indices. Translate those
	// indices to the field's include-null position within each document.
	const auto& mids = state.memory.doc_ids[0];
	const auto& mshards = state.memory.doc_shards[0];
	const auto& mranges = state.memory.xy_index_ranges[0];
	size_t begin = 0;
	for (size_t i = 0; i < mids.size() && i < mranges.size(); ++i) {
		size_t end = mranges[i];
		if (i < mshards.size() && mshards[i] && end > begin) {
			std::shared_lock<wp_shared_mutex> lk(mshards[i]->mutex);
			idx_t pool = mids[i].second;
			if (pool < mshards[i]->doc_pool.size()) {
				const auto& entry = mshards[i]->doc_pool[pool];
				if (field_id < entry.positions_by_field_id.size()) {
					const auto& positions = entry.positions_by_field_id[field_id];
					for (size_t p = begin; p < end; ++p) {
						uint16_t node = state.memory.xy_index_in_json_field_pool[p];
						auto it = std::lower_bound(positions.begin(), positions.end(), static_cast<size_t>(node));
						if (it != positions.end() && *it == static_cast<size_t>(node))
							set_selected(mids[i].first,
								static_cast<uint32_t>(it - positions.begin()));
					}
				}
			}
		}
		begin = end;
	}

	// Disk bitmaps are packed over include-null positions. Decode document
	// boundaries from the field's k=1 mask, then label set bits by doc and
	// local element position. No document materialization is performed.
	for (const auto& R : state.disk) {
		for (size_t j = 0; j < R.parsers.size() && j < R.bitmap_xy.size(); ++j) {
			auto parser = R.parsers[j];
			if (!parser) continue;
			size_t n = parser->getFieldTypeIncludeNullCount(field_id);
			size_t compact_n = parser->getFieldTypeCount(field_id);
			const bool leaf = collection->schema->is_leaf[field_id];
			const size_t bitmap_n = leaf ? compact_n : n;
			if (n == 0 || bitmap_n == 0) continue;
			std::vector<uint64_t> to_root;
			parser->get_to_root_mask_for_field_id(field_id, to_root);
			std::vector<uint64_t> null_mask;
			if (leaf) parser->get_all_null_mask_for_field_id(field_id, null_mask);
			std::vector<size_t> boundaries{0};
			for (size_t p = 0; p < n; ++p)
				if (sync_get_bit(to_root, n, p)) boundaries.push_back(p + 1);
			const size_t doc_count = parser->getDocCount();
			if (boundaries.size() != doc_count + 1) continue;
			FileReader* rd = parser->getReader();
			if (!rd) continue;
			rd->AddRef();
			DocumentSSTableParser tmp(rd, db->options, collection->schema);
			// Leaf bitmaps are packed over all non-null values in the SSTable,
			// not reset at each document boundary. Keep one running position while
			// translating include-null positions to compact column positions.
			size_t compact_pos = 0;
			for (size_t d = 0; d < doc_count; ++d) {
				if (!tmp.getNextDocMsg()) break;
				doc_id_t doc_id = tmp.getNowDocId();
				for (size_t p = boundaries[d]; p < boundaries[d + 1]; ++p) {
					if (!leaf) {
						// Non-leaf bitmaps are include-null/global occurrence
						// bitmaps; p is already the global occurrence position.
						if (sync_get_bit(R.bitmap_xy[j], bitmap_n, p))
							set_selected(doc_id, static_cast<uint32_t>(p - boundaries[d]));
						continue;
					}
					// Leaf R.bitmap_xy is compact (non-null), while p is an
					// include-null position. Translate through null_mask.
					if (!sync_get_bit(null_mask, n, p)) continue;
					if (sync_get_bit(R.bitmap_xy[j], bitmap_n, compact_pos))
						set_selected(doc_id, static_cast<uint32_t>(p - boundaries[d]));
					++compact_pos;
				}
			}
			// The temporary parser owns the extra reader reference.
		}
	}
	uint64_t count = 0;
	for (const auto& [doc_id, bitmap] : selected)
		for (uint64_t word : bitmap)
			count += static_cast<uint64_t>(__builtin_popcountll(word));
	return count;
}

template<typename T>
GroupAggregateResult Transaction::GroupByAggregate(collection_id_t collection_id,
	field_type_t field_id_x, field_type_t field_id_y, ValueFilter<T> filter_x,
	field_type_t group_field_id, const std::vector<GroupAggregateSpec>& aggregates)
{
	GroupAggregateResult out;
	auto collection = db->GetCollectionByCollectionId(collection_id);
	if (!collection || !collection->schema) return out;
	const auto& schema = *collection->schema;
	if (field_id_x >= schema.fields.size() || field_id_y >= schema.fields.size() ||
		group_field_id >= schema.fields.size()) return out;
	// Element-position projection path. QueryElements computes X->LCA->Y and
	// retains the selected Y element positions. All sibling keys/aggregates are
	// fetched by column, aligned by that same position, so no DocumentEntry is
	// materialized and no hierarchy-wide fallback scan is involved.
	auto selected = QueryElements<T>(collection_id, field_id_x, field_id_y, filter_x);
	std::vector<field_type_t> fields{group_field_id};
	for (const auto& a : aggregates) fields.push_back(a.field_id);
	auto as_value = [&](field_type_t f, const std::optional<std::string>& raw)
		-> std::optional<GroupAggregateKey> {
		if (!raw) return std::nullopt;
		try {
			switch (schema.fields[f].type) {
			case FieldType::DOUBLE: return GroupAggregateKey{std::stod(*raw)};
			case FieldType::STRING: case FieldType::ARRAY: case FieldType::BINARY:
				return GroupAggregateKey{*raw};
			default: return GroupAggregateKey{std::stoll(*raw)};
			}
		} catch (...) { return std::nullopt; }
	};
	for (const auto& sel : selected) {
		std::vector<ElementSelection> one{sel};
		auto batch = ProjectedElements(collection_id, one, fields);
		if (batch.empty()) continue;
		auto vals = std::move(batch.begin()->second);
		if (vals.empty()) continue;
		for (size_t selected_index = 0; selected_index < sel.positions.size(); ++selected_index) {
			// ProjectedElements returns columns compressed to selection order;
			// sel.positions is the source include-null position space and must
			// not be used as an index into those compressed vectors.
			if (selected_index >= vals[0].size()) continue;
			auto key = as_value(group_field_id, vals[0][selected_index]);
			if (!key) continue;
			auto& bucket = out.groups[*key];
			bucket.count++;
			if (bucket.values.size() < aggregates.size()) bucket.values.resize(aggregates.size(), 0.0);
			if (bucket.present.size() < aggregates.size()) bucket.present.resize(aggregates.size(), 0);
			for (size_t ai = 0; ai < aggregates.size(); ++ai) {
				const auto& a = aggregates[ai];
				if (a.op == GroupAggregateOp::COUNT) {
					// COUNT is exposed both as the bucket cardinality and as the
					// positional aggregate value, matching HierarchicalAggregate.
					bucket.values[ai] += 1.0;
					bucket.present[ai] = 1;
					continue;
				}
				if (ai + 1 >= vals.size() || selected_index >= vals[ai + 1].size()) continue;
				auto v = as_value(a.field_id, vals[ai + 1][selected_index]);
				if (!v) continue;
				double n = std::visit([](const auto& x) -> double {
					using V = std::decay_t<decltype(x)>;
					if constexpr (std::is_same_v<V, std::string>) return 0.0;
					else return static_cast<double>(x);
				}, *v);
				if (a.op == GroupAggregateOp::SUM) bucket.values[ai] += n;
				else if (a.op == GroupAggregateOp::MIN && (!bucket.present[ai] || n < bucket.values[ai])) bucket.values[ai] = n;
				else if (a.op == GroupAggregateOp::MAX && (!bucket.present[ai] || n > bucket.values[ai])) bucket.values[ai] = n;
				bucket.present[ai] = 1;
			}
		}
	}
	return out;
}
// ==================== 显式实例化模板函数 ====================
#define INSTANTIATE_BITMAP_STATE(T) \
template BitmapXYState Transaction::StartBitmapFilter<T>(collection_id_t, field_type_t, field_type_t, ValueFilter<T>); \
template BitmapXYState Transaction::ContinueBitmapFilter<T>(collection_id_t, BitmapXYState, field_type_t, ValueFilter<T>);
INSTANTIATE_BITMAP_STATE(uint8_t)
INSTANTIATE_BITMAP_STATE(int32_t)
INSTANTIATE_BITMAP_STATE(int64_t)
INSTANTIATE_BITMAP_STATE(double)
	INSTANTIATE_BITMAP_STATE(std::string)
	#undef INSTANTIATE_BITMAP_STATE
	template BitmapXYState Transaction::StartBitmapFilterWithYFilter<std::string, int64_t>(
		collection_id_t, field_type_t, ValueFilter<std::string>, field_type_t,
		ValueFilter<int64_t>);
template std::vector<doc_id_t> Transaction::QueryDocuments<uint8_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<uint8_t>);
template std::vector<doc_id_t> Transaction::QueryDocuments<int32_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int32_t>);
template std::vector<doc_id_t> Transaction::QueryDocuments<int64_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int64_t>);
template std::vector<doc_id_t> Transaction::QueryDocuments<double>(collection_id_t, field_type_t, field_type_t, ValueFilter<double>);
template std::vector<doc_id_t> Transaction::QueryDocuments<std::string>(collection_id_t, field_type_t, field_type_t, ValueFilter<std::string>);
template std::vector<ElementSelection> Transaction::QueryElements<uint8_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<uint8_t>);
template GroupAggregateResult Transaction::GroupByAggregate<uint8_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<uint8_t>, field_type_t, const std::vector<GroupAggregateSpec>&);
template std::vector<ElementSelection> Transaction::QueryElements<int32_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int32_t>);
template GroupAggregateResult Transaction::GroupByAggregate<int32_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int32_t>, field_type_t, const std::vector<GroupAggregateSpec>&);
template std::vector<ElementSelection> Transaction::QueryElements<int64_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int64_t>);
template GroupAggregateResult Transaction::GroupByAggregate<int64_t>(collection_id_t, field_type_t, field_type_t, ValueFilter<int64_t>, field_type_t, const std::vector<GroupAggregateSpec>&);
template std::vector<ElementSelection> Transaction::QueryElements<double>(collection_id_t, field_type_t, field_type_t, ValueFilter<double>);
template GroupAggregateResult Transaction::GroupByAggregate<double>(collection_id_t, field_type_t, field_type_t, ValueFilter<double>, field_type_t, const std::vector<GroupAggregateSpec>&);
template std::vector<ElementSelection> Transaction::QueryElements<std::string>(collection_id_t, field_type_t, field_type_t, ValueFilter<std::string>);
template GroupAggregateResult Transaction::GroupByAggregate<std::string>(collection_id_t, field_type_t, field_type_t, ValueFilter<std::string>, field_type_t, const std::vector<GroupAggregateSpec>&);
template std::vector<std::optional<uint8_t>> Transaction::GetDocFieldValues<uint8_t>(collection_id_t, doc_id_t, field_type_t);
template std::vector<std::optional<int32_t>> Transaction::GetDocFieldValues<int32_t>(collection_id_t, doc_id_t, field_type_t);
template std::vector<std::optional<int64_t>> Transaction::GetDocFieldValues<int64_t>(collection_id_t, doc_id_t, field_type_t);
template std::vector<std::optional<double>> Transaction::GetDocFieldValues<double>(collection_id_t, doc_id_t, field_type_t);
template std::vector<std::optional<std::string>> Transaction::GetDocFieldValues<std::string>(collection_id_t, doc_id_t, field_type_t);
}
