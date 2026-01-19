#include "BACH/db/Transaction.h"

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
		collection->delete_document(doc_id, write_epoch);  // Assume this method exists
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
	}


	// 从x到y进行过滤
	/*
		1. 找到x和y的lca
		2. 在磁盘中执行x到lca的过滤，同样得到【parser数量】个的bitmap_lca与bitmap_lca_to_root(bitmap_lca_to_root就是lca对root的mask掩码)
			这一步通过parser.filter_columnar_data_by_bitmap_from_x_to_lca来实现
		3. 在内存中执行x到lca的过滤，得到一个bitmap_lca与vector<lca_id>，vector<lca_id>是一个跟bitmap_lca对应的lca_id列表
		4. 将这些bitmap_lca与vector<lca_id>进行互通，也就是当某一个bitmap_lca的某一位为1时，那么对应的vector<lca_id>的在其他bitmap中的相应位也必须为1
		5. 将这些bitmap_lca和vector<lca_id>当作参数，在内存和磁盘中分别进行lca到y的过滤
		6. 得到一系列bitmap（磁盘）和vector<lca_id>（内存），这些bitmap和vector<lca_id>就是从x到y的过滤结果
	*/
	std::shared_ptr<vector<uint64_t>> Transaction::FilterDocumentByBitmapFromXToY(Collection* collection, doc_id_t doc_id, time_t timestamp) {
		
	}
}