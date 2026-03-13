#include "BACH/db/Transaction.h"
#include "BACH/memory/DocumentCollectionManager.h"
#include "BACH/sstable/Version.h"
#include "BACH/sstable/DocumentSSTableParser.h"
#include <algorithm>
#include <unordered_map>
#include <immintrin.h>

namespace BACH
{
	Transaction::Transaction(time_t _write_epoch, time_t _read_epoch,
		DB* db, Version* _version, time_t pos) :
		write_epoch(_write_epoch), read_epoch(_read_epoch), db(db), version(_version), time_pos(pos) {}
	Transaction::Transaction(Transaction&& txn) :
		write_epoch(txn.write_epoch), read_epoch(txn.read_epoch),
		db(txn.db), version(txn.version), time_pos(txn.time_pos)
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
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			std::cerr << "Collection not found: " << collection_id << std::endl;
			return MAXDOCID;
		}
		return collection->add_new_document(document, write_epoch);
	}

	// todo() 实现
	void Transaction::UpdateDocument(collection_id_t collection_id, document_t document, int update_type)
	{
		// if (write_epoch == MAXTIME) {
		// 	return;
		// }
		// auto collection = db->GetCollectionByCollectionId(collection_id);
		// if (!collection) {
		// 	std::cerr << "Collection not found: " << collection_id << std::endl;
		// 	return;
		// }
		// DocumentEntry entry(0, document, write_epoch);
		// PrimaryKeyValue primary_key = entry.parse_doc_value(document, schema.get());
		// doc_id_t doc_id = collection->find_doc_id_by_primary_key(primary_key);
		// if (doc_id == 0) {
		// 	throw std::runtime_error("Document with primary key not found");
		// }
		// auto old_document_entry = GetDocument(collection, doc_id, write_epoch);
		// if (old_document_entry == nullptr) {
		// 	throw std::runtime_error("Document not found");
		// }
		// entry->merger_entry();
		// collection->add_document(entry, doc_id, write_epoch, false);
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
		// TODO: 实现通过doc_id删除的功能
		// 当前delete_document需要主键值，这里需要添加通过doc_id查找主键的逻辑
		// collection->delete_document(primary_key, write_epoch);
	}

	std::shared_ptr<DocumentEntry> Transaction::GetDocument(Collection* collection, doc_id_t doc_id, time_t timestamp)
	{
		// 内存中查询doc_id
		auto memory_document_entry = collection->get_document_entry(doc_id, timestamp);

		// sstable中查询doc_id
		VersionIterator iter(version, collection->collection_id, doc_id);
		while (!iter.End()) {
			if (doc_id - iter.GetFile()->doc_id_b < iter.GetFile()->filter->size())
			if ((*iter.GetFile()->filter)[doc_id - iter.GetFile()->doc_id_b])
			{
				DocumentSSTableParser parser(db->ReaderCaches->find(iter.GetFile()), db->options, collection->schema);
				// 在sstable中根据doc_id获取document_entry
				auto found = parser.getDocumentEntry(doc_id);
				if (found != nullptr)
					return found;
			}
			iter.next();
		}
		return nullptr;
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
		const ValueFilter<T>& filter_x, std::vector<DiskXYResult>& disk_x_results, MemoryXYNodeInfo& memory_xy_node_info, time_t read_epoch)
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

		// 1. 对内存进行关于属性x的过滤，并由过滤后的memory_xy_node_info得到memory_lca_node_info
		auto memory_lca_node_info = get_memory_lca_node_info_from_memory_xy_node_info(collection, memory_xy_node_info, field_id_x, field_id_lca, filter_x, read_epoch);

		// 2. 对磁盘每层的DiskXYResult通过其中的parser.filter_columnar_data_by_bitmap_from_x_to_lca获得DiskLcaResult（会通过bitmap_x进行过滤以及生成对应的bitmap_lca）
		std::vector<DiskLcaResult> disk_lca_results;
		for (size_t i = 0; i < disk_x_results.size(); ++i) {
			auto new_disk_lca_result = DiskLcaResult(disk_x_results[i].doc_ids, disk_x_results[i].parser_ids,disk_x_results[i].parsers);
			for (size_t j = 0; j < disk_x_results[i].parsers.size(); ++j) {
				auto parser = disk_x_results[i].parsers[j];
				new_disk_lca_result.bitmap_lca[j] = parser->filter_columnar_data_by_bitmap_from_x_to_lca(field_id_x, field_id_lca, disk_x_results[i].bitmap_xy[j], filter_x, read_epoch);
				parser->get_kth_mask_for_field_id(field_id_lca, new_disk_lca_result.bitmap_lca_to_root[j], 1);
				parser->get_all_null_mask_for_field_id(field_id_x, new_disk_lca_result.bitmap_lca_null_mask[j]);
			}
			
			disk_lca_results.push_back(new_disk_lca_result);
		}
		
		// 3. 对内存和磁盘的过滤结果进行互通，即通过sync_multi_layer_doc_ids函数，对多层出现的doc_id进行互通
		sync_multi_layer_doc_ids(collection, field_id_lca, memory_lca_node_info, disk_lca_results, read_epoch);

		// 4. 对内存互通完的memory_lca_node_info通过get_memory_xy_node_info_from_memory_lca_node_info得到memory_xy_node_info
		auto new_memory_xy_node_info = get_memory_xy_node_info_from_memory_lca_node_info(collection, memory_lca_node_info, field_id_y, field_id_lca);

		// 5. 对磁盘层互通完的DiskLcaResult通过parser.filter_columnar_data_by_bitmap_from_lca_to_y得到DiskXYResult（会通过bitmap_lca进行生成对应的bitmap_y(不包括null，未进行属性y上的过滤)）
		// 这里直接复用std::vector<DiskXYResult>& disk_x_results，只需要改其中的bitmap_xy即可
		for (size_t i = 0; i < disk_lca_results.size(); ++i) {
			for (size_t j = 0; j < disk_lca_results[i].parsers.size(); ++j) {
				auto parser = disk_lca_results[i].parsers[j];
				// disk_x_results[i].bitmap_xy[j].clear(); 不需要手动clear(),filter_columnar_data_by_bitmap_from_lca_to_y中是std::move(bitmap_lca)
				disk_x_results[i].bitmap_xy[j] = parser->filter_columnar_data_by_bitmap_from_lca_to_y(field_id_lca, field_id_y, disk_lca_results[i].bitmap_lca[j]);
			}
		}
		return std::make_pair(std::move(new_memory_xy_node_info), std::move(disk_x_results));
	}

	// 对多层出现的doc_id进行互通
	void Transaction::sync_multi_layer_doc_ids(Collection* collection, field_type_t lca_field_id, MemoryLcaNodeInfo& memory_lca_node_info,
		std::vector<DiskLcaResult>& disk_results, time_t read_epoch)
	{
		// doc_id_index[0]代表memory_lca_node_infot中的doc_id的索引，doc_id_index[i]代表disk_results[i-1]中的doc_id的索引
		std::vector<size_t> doc_id_index;
		doc_id_index.resize(disk_results.size() + 1, 0);
		
		// 剪枝用的
		doc_id_t disk_min_doc_id = std::numeric_limits<doc_id_t>::max();

		// 多路归并扫描
		while (true) {
			// 找到当前所有层中最小的doc_id
			doc_id_t min_doc_id = std::numeric_limits<doc_id_t>::max();
			std::vector<size_t> candidate_layers; // 有最小doc_id的层级
			
			// 检查memory层
			if (doc_id_index[0] < memory_lca_node_info.doc_ids[0].size()) {
				doc_id_t current_id = memory_lca_node_info.doc_ids[0][doc_id_index[0]].first;
				if (current_id < min_doc_id) {
					min_doc_id = current_id;
					candidate_layers = {0};
				} else if (current_id == min_doc_id) {
					candidate_layers.push_back(0);
				}
			}
			if(disk_min_doc_id > min_doc_id) {
				doc_id_index[0]++;
				continue;
			}
			
			// 检查所有disk层
			for (size_t i = 0; i < disk_results.size(); ++i) {
				size_t layer_index = i + 1; // 1-based for disk layers
				if (doc_id_index[layer_index] < disk_results[i].doc_ids->size()) {
					doc_id_t current_id = (*disk_results[i].doc_ids)[doc_id_index[layer_index]].first;
					disk_min_doc_id = disk_min_doc_id < current_id ? disk_min_doc_id : current_id;
					if (current_id < min_doc_id) {
						min_doc_id = current_id;
						candidate_layers = {layer_index};
					} else if (current_id == min_doc_id) {
						candidate_layers.push_back(layer_index);
					}
				}
			}
			// 如果没有更多doc_id，结束扫描
			if (candidate_layers.empty()) {
				break;
			}
			
			// lca_values_map[lca_value] = true表示这个lca过滤结果为true,因为uint8_t最多有256种取值，所以数组大小是256
			bool lca_values_map[256] = {false};
			// 将内存读出来的lca_value与memory_lca_node_info中的lca_index_in_json_field_pool存放这个lca_value的index进行关联，避免再次重复读取lca_value
			size_t lca_value_related_lca_index_in_memory[256] = {SIZE_MAX};
			// 记录lca_value在disk层中对应的index即(bitmap_lca_to_root_index, bitmap_lca_to_root_index_in_uint64)
			std::vector<std::vector<std::pair<size_t, size_t>>> lca_value_related_lca_index_in_disk(
				disk_results.size(), 
				std::vector<std::pair<size_t, size_t>>(256, std::make_pair(SIZE_MAX, SIZE_MAX))
			);
			if (candidate_layers.size() > 1) {
				// 然后对这些层进行lca的互通操作，因为这些层有相同的doc_id(也就是min_doc_id)
				for (size_t layer : candidate_layers) {
					if (layer == 0) {
						// 在memory层
						auto shard = collection->get_active_shard();
						auto doc_pool_index = memory_lca_node_info.doc_ids[0][doc_id_index[0]].second;
						auto doc_entry = shard->doc_pool[doc_pool_index];
						size_t lca_values_begin = doc_id_index[0]-1 >= 0 ? memory_lca_node_info.lca_index_ranges[0][doc_id_index[0]-1] : 0;
						size_t lca_values_end = memory_lca_node_info.lca_index_ranges[0][doc_id_index[0]];
						// doc_id对应的lca值在lca_values的区间是[lca_values_begin, lca_values_end)
						for (size_t j = lca_values_begin; j < lca_values_end; ++j) {
							uint8_t lca_value = doc_entry.get_lca_field_value(memory_lca_node_info.lca_index_in_json_field_pool[j].first);
							lca_value_related_lca_index_in_memory[lca_value] = j;
							lca_values_map[lca_value] = lca_values_map[lca_value] || memory_lca_node_info.lca_index_in_json_field_pool[j].second;
						}
					} else {
						// 在disk层
						// doc_id_index[layer]代表disk_results[layer-1]中的doc_ids遍历的位置，从而通过disk_results[layer-1]中的parser_ids_index获取对应的parser_id得到相应的parser(parser用于取lca_value)

						// 找到当前遍历的doc_id对应存放的parser
						while((*disk_results[layer-1].parser_ids)[disk_results[layer-1].parser_ids_index].second <= doc_id_index[layer]) {
							disk_results[layer-1].parser_ids_index ++;
							// 因为遍历到新的parser了，所以也是遍历到新的bitmap_lca，因此index进行初始化从0开始计算位置
							disk_results[layer-1].bitmap_lca_to_root_index = 0;
							disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 = 0;
						}
						auto parser_index = disk_results[layer-1].parser_ids_index;
						auto parser = disk_results[layer-1].parsers[parser_index];
						auto bitmap_lca = disk_results[layer-1].bitmap_lca[parser_index];
						auto bitmap_lca_to_root = disk_results[layer-1].bitmap_lca_to_root[parser_index];

						// 记录bitmap_lca_null_mask中1的位置
						std::vector<std::pair<size_t, size_t>> bitmap_lca_null_mask_one_positions;


						size_t num = 0; // 记录bitmap_lca_to_root中需要过滤掉的1的数量
						if (disk_results[layer-1].parser_is_first_visit[parser_index]) {
							num = (*disk_results[layer-1].doc_ids)[doc_id_index[layer]].second;
							disk_results[layer-1].parser_is_first_visit[parser_index] = false;
						}
						else {
							num = (*disk_results[layer-1].doc_ids)[doc_id_index[layer]].second - (*disk_results[layer-1].doc_ids)[doc_id_index[layer]-1].second - 1;
						}
						while(num > 0) {
							uint64_t x = bitmap_lca_to_root[disk_results[layer-1].bitmap_lca_to_root_index] & ((-1ULL) >> disk_results[layer-1].bitmap_lca_to_root_index_in_uint64);
							size_t bit_count = _mm_popcount_u64(x);
							if (bit_count >= num) {
								x <<= disk_results[layer-1].bitmap_lca_to_root_index_in_uint64;
								while(num > 0) {
									while((x & (1ULL << 63)) == 0) {
										disk_results[layer-1].bitmap_lca_to_root_index_in_uint64++;
										x <<= 1;
									}
									disk_results[layer-1].bitmap_lca_to_root_index_in_uint64++;
									if(disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 >= 64) {
										disk_results[layer-1].one_num_in_bitmap_lca_null_mask += _mm_popcount_u64(disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index]);
										disk_results[layer-1].bitmap_lca_to_root_index++;
										disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 = 0;
									}
									num--;
								}
							}
							else {
								num -= bit_count;
								disk_results[layer-1].one_num_in_bitmap_lca_null_mask += _mm_popcount_u64(disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index]);
								disk_results[layer-1].bitmap_lca_to_root_index++;
								disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 = 0;
							}
						}
						// [bitmap_lca_to_root_begin, bitmap_lca_to_root_end]属于当前doc_id在掩码中的区间
						auto bitmap_lca_to_root_begin = std::pair<size_t, size_t>(disk_results[layer-1].bitmap_lca_to_root_index, disk_results[layer-1].bitmap_lca_to_root_index_in_uint64);

						// (field_value_index_begin, field_value_index_end]代表field_value中的区间，因为是1的个数，所以需要减1，因为field_value_index是从0开始的
						auto field_value_index_begin = disk_results[layer-1].one_num_in_bitmap_lca_null_mask + _mm_popcount_u64(disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index] >> (64 - disk_results[layer-1].bitmap_lca_to_root_index_in_uint64));

						// 通过lca_to_root的mask掩码，找到bitmap_lca_to_root的结束位置
						// 如果下个1在同一个uint64内则遍历这个uint64找下个1的位置，如果下个1不在同一个uint64内则一直遍历直到找到下一个1
						if ((bitmap_lca_to_root[disk_results[layer-1].bitmap_lca_to_root_index] & ((-1ULL) >> disk_results[layer-1].bitmap_lca_to_root_index_in_uint64)) == 0) {
							auto now_null_mask = disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index] << disk_results[layer-1].bitmap_lca_to_root_index_in_uint64;
							auto pos = disk_results[layer-1].bitmap_lca_to_root_index_in_uint64;
							// disk_results[layer-1].one_num_in_bitmap_lca_null_mask += _mm_popcount_u64(now_null_mask);
							while(now_null_mask != 0) {
								if(now_null_mask & (1ULL << 63)) {
									bitmap_lca_null_mask_one_positions.push_back(std::make_pair(disk_results[layer-1].bitmap_lca_to_root_index, pos));
								}
								pos++;
								now_null_mask <<= 1;
							}
							disk_results[layer-1].bitmap_lca_to_root_index++;
							disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 = 0;
							while(bitmap_lca_to_root[disk_results[layer-1].bitmap_lca_to_root_index] == 0) {
								auto now_null_mask = disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index];
								pos = 0;
								while(now_null_mask != 0) {
									if(now_null_mask & (1ULL << 63)) {
										bitmap_lca_null_mask_one_positions.push_back(std::make_pair(disk_results[layer-1].bitmap_lca_to_root_index, pos));
									}
									pos++;
									now_null_mask <<= 1;
								}
								// disk_results[layer-1].one_num_in_bitmap_lca_null_mask += _mm_popcount_u64(disk_results[layer-1].bitmap_lca_null_mask[disk_results[layer-1].bitmap_lca_to_root_index]);
								disk_results[layer-1].bitmap_lca_to_root_index++;
							}
						}
						uint64_t mask = bitmap_lca_to_root[disk_results[layer-1].bitmap_lca_to_root_index] << disk_results[layer-1].bitmap_lca_to_root_index_in_uint64;
						uint64_t null_mask = disk_results[layer-1].bitmap_lca_null_mask[parser_index][disk_results[layer-1].bitmap_lca_to_root_index] << disk_results[layer-1].bitmap_lca_to_root_index_in_uint64;
						while((mask & (1LL << 63)) == 0) {
							if(null_mask & (1ULL << 63)) {
								bitmap_lca_null_mask_one_positions.push_back(std::make_pair(disk_results[layer-1].bitmap_lca_to_root_index, disk_results[layer-1].bitmap_lca_to_root_index_in_uint64));
							}
							null_mask <<= 1;
							disk_results[layer-1].bitmap_lca_to_root_index_in_uint64++;
							mask <<= 1;
						}
						auto bitmap_lca_to_root_end = std::pair<size_t, size_t>(disk_results[layer-1].bitmap_lca_to_root_index, disk_results[layer-1].bitmap_lca_to_root_index_in_uint64);
						// auto field_value_index_end = disk_results[layer-1].one_num_in_bitmap_lca_null_mask + _mm_popcount_u64(disk_results[layer-1].bitmap_lca_null_mask[disk_results[layer-1].bitmap_lca_to_root_index] >> (63 - disk_results[layer-1].bitmap_lca_to_root_index_in_uint64));
						auto field_value_index_end = field_value_index_begin + bitmap_lca_null_mask_one_positions.size();
						disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 ++;
						if(disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 >= 64) {
							disk_results[layer-1].bitmap_lca_to_root_index++;
							disk_results[layer-1].bitmap_lca_to_root_index_in_uint64 = 0;
						}
						// 根据(field_value_index_begin,field_value_index_end]获取lca_value并更新lca_values_map
						for (size_t j = 0; j < bitmap_lca_null_mask_one_positions.size(); ++j) {
							uint8_t lca_value = parser->getSpecialPositionFieldValue(lca_field_id, j + field_value_index_begin - 1, read_epoch);
							lca_value_related_lca_index_in_disk[layer-1][lca_value] = bitmap_lca_null_mask_one_positions[j];
							// 找到lca_value后，更新lca_values_map，lca_values_map是互通各个disk层以及内存层的过滤结果的
							bool& target = lca_values_map[lca_value];
							bool bit_is_set = (disk_results[layer-1].bitmap_lca[parser_index][bitmap_lca_null_mask_one_positions[j].first] & (1ULL << (63 - bitmap_lca_null_mask_one_positions[j].second))) != 0;
							target = target || bit_is_set;
						} 
					}

				}
				// 对所有层进行互通
				for (size_t layer : candidate_layers) {
					for (size_t i = 0; i < 256; ++i) {
						if (lca_values_map[i]) {
							// 如果memory层有这个lca_value，则更新memory_lca_node_info中的这个lca_value的过滤结果为true(之前未互通前过滤结果可能为true，也可能为false)
							if (lca_value_related_lca_index_in_memory[i] != SIZE_MAX) {
								memory_lca_node_info.lca_index_in_json_field_pool[lca_value_related_lca_index_in_memory[i]].second = true;
							}
							// 如果disk层有这个lca_value，则更新disk_results[layer-1]中的这个lca_value对应的bitmap_lca中的过滤结果为1(之前未互通前过滤结果可能为1，也可能为0)
							if (lca_value_related_lca_index_in_disk[layer-1][i].first != SIZE_MAX) {
								auto parser_index = disk_results[layer-1].parser_ids_index;
								disk_results[layer-1].bitmap_lca[parser_index][lca_value_related_lca_index_in_disk[layer-1][i].first] |= (1ULL << (63 - lca_value_related_lca_index_in_disk[layer-1][i].second));
							}
						}
					}
				}
				// 将disk_min_doc_id初始化
				disk_min_doc_id = std::numeric_limits<doc_id_t>::max();
			}
			

			// 移动所有有最小doc_id的层的索引
			for (size_t layer : candidate_layers) {
				doc_id_index[layer]++;
			}	
		}
	}

	// 在内存中将进行x->lca这一步过滤，即先对MemoryXYNodeInfo中的属性x进行过滤筛选，然后通过MemoryXYNodeInfo获得MemoryLcaNodeInfo
	template<typename T>
	std::shared_ptr<MemoryLcaNodeInfo> Transaction::get_memory_lca_node_info_from_memory_xy_node_info(Collection* collection, MemoryXYNodeInfo& memory_xy_node_info, field_type_t field_id_xy, field_type_t field_id_lca, ValueFilter<T>& value_filter, time_t time)
	{

		auto memory_lca_node_info = std::make_shared<MemoryLcaNodeInfo>();
		memory_lca_node_info->doc_ids[0] = memory_xy_node_info.doc_ids[0];
		memory_lca_node_info->doc_ids[1] = memory_xy_node_info.doc_ids[1];
		for (size_t shard_index = 0; shard_index < 2; shard_index++) {
			auto shard = shard_index == 0 ? collection->get_active_shard() : collection->get_inactive_shard();
			bool lca_is_filter[256] = {false};
			size_t begin = shard_index == 0 ? 0 : memory_xy_node_info.xy_index_ranges[shard_index - 1][memory_xy_node_info.doc_ids[shard_index - 1].size()];
			for (size_t i = 0; i < memory_xy_node_info.doc_ids[shard_index].size(); i++) {
				size_t end = memory_xy_node_info.xy_index_ranges[shard_index][i];
				auto doc_index = memory_xy_node_info.doc_ids[shard_index][i].second;
				auto entry = shard->doc_pool[doc_index];
				if (!entry.deleted) {
					bool lca_is_filter[256] = {false};
					for (size_t j = begin; j < end; j++) {
						auto x_index = memory_xy_node_info.xy_index_in_json_field_pool[j];
						auto begin_idx = entry.json_field_pool[x_index].begin;
						auto end_idx = entry.json_field_pool[x_index].end;
						if (end_idx == (uint16_t)-1) {
							// 如果是null节点，直接跳过
							continue;
						}
						auto x_value_string = entry.content.substr(begin_idx, end_idx - begin_idx);
						T x_value = string_to_value<T>(x_value_string);

						// 如果不符合过滤条件，那么这个x属性就不需要进行lca的过滤了，直接pass掉
						if (!value_filter.is_filter(x_value)) {
							continue;
						}
						// 通过x_index向lca遍历得到lca_index
						auto pre = entry.pre[x_index];
						while(entry.json_field_pool[pre].field_type_index != field_id_lca) {
							pre = entry.pre[pre];
						}
						// json_field_pool中放的是TreePointEntry，其中有begin和end参数，如果是非叶子节点，那么其begin参数就是这个节点的value，end参数无效；如果是叶子节点，那么其value值就是entry.content中的[begin,end)部分
						// 这里lca一定是非叶子节点，所以直接取begin的值即可
						lca_is_filter[entry.json_field_pool[pre].begin] = true;
					}
					for (size_t j = 0; j < entry.positions_by_field_id[field_id_lca].size(); j++) {
						auto lca_index = entry.positions_by_field_id[field_id_lca][j];
						auto lca_value = entry.json_field_pool[lca_index].begin;
						memory_lca_node_info->lca_index_in_json_field_pool.push_back(std::make_pair(lca_index, lca_is_filter[lca_value]));
					}
				}
				memory_lca_node_info->lca_index_ranges[shard_index].push_back(memory_lca_node_info->lca_index_in_json_field_pool.size());
			}
			begin = end;
		}
		return memory_lca_node_info;
	}

	// 在内存中将进行lca->y这一步过滤，即通过MemoryLcaNodeInfo获得MemoryXYNodeInfo
	std::shared_ptr<MemoryXYNodeInfo> Transaction::get_memory_xy_node_info_from_memory_lca_node_info(Collection* collection, MemoryLcaNodeInfo& memory_lca_node_info, field_type_t field_id_xy, field_type_t field_id_lca)
	{
		auto memory_xy_node_info = std::make_shared<MemoryXYNodeInfo>();
		memory_xy_node_info->doc_ids[0] = memory_lca_node_info.doc_ids[0];
		memory_xy_node_info->doc_ids[1] = memory_lca_node_info.doc_ids[1];

		auto path = collection->schema->get_path_from_lca_to_x(field_id_lca, field_id_xy);
		
		for (size_t shard_index = 0; shard_index < 2; shard_index++) {
			auto shard = shard_index == 0 ? collection->get_active_shard() : collection->get_inactive_shard();
			bool lca_is_filter[256] = {false};
			size_t begin = shard_index == 0 ? 0 : memory_lca_node_info.lca_index_ranges[shard_index - 1][memory_lca_node_info.doc_ids[shard_index - 1].size()];
			for (size_t i = 0; i < memory_lca_node_info.doc_ids[shard_index].size(); i++) {
				size_t end = memory_lca_node_info.lca_index_ranges[shard_index][i];
				auto doc_index = memory_lca_node_info.doc_ids[shard_index][i].second;
				auto entry = shard->doc_pool[doc_index];
				if (!entry.deleted) {
					for (size_t j = begin; j < end; j++) {
						if(!memory_lca_node_info.lca_index_in_json_field_pool[j].second) {
							continue;
						}
						auto lca_index = memory_lca_node_info.lca_index_in_json_field_pool[j].first;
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
			}
			begin = end;
		}

		return memory_xy_node_info;
	}

	// 将string转换为对应类型的值
	template<typename T>
	T string_to_value(const std::string& str) {
		if constexpr (std::is_same_v<T, int32_t>) {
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

	// 显式实例化模板函数
	template std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y<uint8_t>;
	template std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y<int32_t>;
	template std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y<int64_t>;
	template std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y<double>;
	template std::pair<MemoryXYNodeInfo, std::vector<DiskXYResult>> Transaction::filter_from_x_to_y<std::string>;

}
