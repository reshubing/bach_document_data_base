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

	void Transaction::UpdateDocument(collection_id_t collection_id, document_t document, int update_type)
	{
		if (write_epoch == MAXTIME) {
			return;
		}
		auto collection = db->GetCollectionByCollectionId(collection_id);
		if (!collection) {
			std::cerr << "Collection not found: " << collection_id << std::endl;
			return;
		}
		DocumentEntry entry(0, document, write_epoch);
		PrimaryKeyValue primary_key = entry.parse_doc_value(document, schema.get());
		doc_id_t doc_id = collection->find_doc_id_by_primary_key(primary_key);
		if (doc_id == 0) {
			throw std::runtime_error("Document with primary key not found");
		}
		// todo() entry的pre_version给做了
		auto old_document_entry = GetDocument(collection, doc_id, write_epoch);
		if (old_document_entry == nullptr) {
			throw std::runtime_error("Document not found");
		}
		// todo() 写个entry合并函数，将entry和old_document_entry合并
		entry->merger_entry();
		collection->add_document(entry, doc_id, write_epoch, false);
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
		auto old_document_entry = collection->get_document_entry(doc_id, timestamp);
		// 如果未找到说明doc_id最新的数据已经落盘了
		if (old_document_entry == nullptr) {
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
		else {
			return old_document_entry;
		}
	}

	// // New: GetDocumentCount
	// size_t Transaction::GetDocumentCount(collection_id_t collection_id)
	// {
	// 	auto collection = db->GetCollectionByCollectionId(collection_id);
	// 	if (!collection) {
	// 		std::cerr << "Collection not found: " << collection_id << std::endl;
	// 		return 0;
	// 	}
	// 	return collection->get_document_count();  // No time param, total count
	// }
}