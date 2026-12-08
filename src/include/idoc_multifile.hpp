#pragma once
// Shared multi-file plumbing for the flat IDoc readers. One resolved path argument
// (an exact path OR a glob) is expanded through DuckDB's virtual filesystem — so the
// same code reads local files, an `s3://bucket/idocs/*.idoc` prefix over httpfs, etc.
// Files are read and parsed lazily, one at a time, as the scan streams rows.

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

#include "idoc_format.hpp"
#include "idoc_xml.hpp"
#include "idoc_slice.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>

namespace duckdb {

// Read a whole file through the VFS (local, httpfs/s3, gcs, hf, …).
inline std::string IdocReadWholeFile(ClientContext &context, const std::string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = static_cast<idx_t>(handle->GetFileSize());
	std::string buffer;
	buffer.resize(size);
	idx_t total = 0;
	while (total < size) {
		auto n = handle->Read(reinterpret_cast<void *>(&buffer[total]), size - total);
		if (n <= 0) {
			throw IOException("short read on '%s': got %llu of %llu bytes", path, (unsigned long long)total,
			                  (unsigned long long)size);
		}
		total += static_cast<idx_t>(n);
	}
	return buffer;
}

// Expand the path argument into a concrete, sorted file list. Exact paths pass through
// unchanged (preserving single-file "file not found" errors); glob patterns are
// expanded via the VFS. A LIST(VARCHAR) value is accepted too — each element expanded
// and concatenated.
inline vector<std::string> IdocResolvePaths(ClientContext &context, const Value &arg) {
	vector<std::string> out;
	auto add_one = [&](const std::string &p) {
		if (!FileSystem::HasGlob(p)) {
			out.push_back(p);
			return;
		}
		auto &fs = FileSystem::GetFileSystem(context);
		// FileSystem::Glob(path, opener) has a stable signature across DuckDB
		// versions, whereas GlobFiles has diverged before (ClientContext& in 1.4,
		// FileGlobInput in 1.5). Glob returns empty on no match — we raise our
		// own BinderException below, matching the previous ALLOW_EMPTY behaviour.
		auto files = fs.Glob(p);
		if (files.empty()) {
			throw BinderException("sap_idoc: no files match the pattern '%s'", p);
		}
		for (auto &f : files) {
			out.push_back(f.path);
		}
	};
	if (arg.type().id() == LogicalTypeId::LIST) {
		for (auto &e : ListValue::GetChildren(arg)) {
			add_one(e.ToString());
		}
	} else {
		add_one(arg.ToString());
	}
	std::sort(out.begin(), out.end());
	return out;
}

// First non-whitespace byte is '<' -> IDoc-XML.
inline bool IdocLooksLikeXml(const std::string &data) {
	for (char c : data) {
		unsigned char u = static_cast<unsigned char>(c);
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || u == 0xEF || u == 0xBB || u == 0xBF) {
			continue;
		}
		return c == '<';
	}
	return false;
}

// Build a control-only ParsedIdoc from an IDoc-XML image (no dictionary needed).
inline erpl_idoc::ParsedIdoc IdocParseXmlControl(const std::string &xml) {
	erpl_idoc::ParsedIdoc parsed;
	parsed.framing = erpl_idoc::Framing::FIXED;
	auto idocs = erpl_idoc::ParseIdocXml(xml);
	int64_t dk = 0, idx = 0;
	for (auto &idoc : idocs) {
		dk++;
		std::vector<std::string> vals;
		for (auto &f : erpl_idoc::EDI_DC40_FIELDS) {
			vals.push_back(erpl_idoc::XmlFieldValue(idoc.control, f.name));
		}
		parsed.records.push_back(erpl_idoc::IdocRecord {dk, idx++, true, erpl_idoc::EncodeControl(vals)});
	}
	return parsed;
}

// Read + parse one file (flat, or IDoc-XML control when allow_xml_control).
inline erpl_idoc::ParsedIdoc IdocParseFile(ClientContext &context, const std::string &path, bool lenient,
                                           bool has_override, erpl_idoc::Framing framing_override,
                                           bool allow_xml_control) {
	auto data = IdocReadWholeFile(context, path);
	if (IdocLooksLikeXml(data)) {
		if (!allow_xml_control) {
			throw InvalidInputException("'%s' is IDoc-XML: use sap_idoc_read_xml(...) or sap_idoc_xml_to_records(...); "
			                            "this function operates on the flat form.",
			                            path);
		}
		return IdocParseXmlControl(data);
	}
	if (lenient) {
		return erpl_idoc::ParseImageLenient(data);
	}
	auto fr = has_override ? framing_override : erpl_idoc::DetectFraming(data);
	return erpl_idoc::ParseImage(data, fr);
}

// Read the rest of an open file handle into a string (used only for the whole-file
// IDoc-XML control path, which tinyxml cannot stream).
inline std::string IdocReadRemaining(FileHandle &handle) {
	std::string out;
	char tmp[8192];
	for (;;) {
		auto n = handle.Read(reinterpret_cast<void *>(tmp), sizeof(tmp));
		if (n <= 0) {
			break;
		}
		out.append(tmp, static_cast<size_t>(n));
	}
	return out;
}

// ---- Parallel, constant-memory scan state -----------------------------------
// GLOBAL state = the immutable work queue of files (one file = one split) plus an
// atomic cursor threads pull from. MaxThreads() reports file-granular parallelism.
// One unit of work: a whole file, or a byte range of a large one (perf plan phase 3b).
struct IdocUnit {
	idx_t file;
	bool range = false;
	erpl_idoc::IdocRange bounds {0, 0, 0, 0};
	erpl_idoc::Framing framing = erpl_idoc::Framing::FIXED;
};

struct IdocGlobalState : public GlobalTableFunctionState {
	vector<std::string> files;
	vector<IdocUnit> units;            // claimed in order; a unit's index is its batch index
	std::atomic<idx_t> next_file {0}; // the next unit to claim
	bool lenient = false;
	bool has_framing_override = false;
	erpl_idoc::Framing framing_override = erpl_idoc::Framing::FIXED;
	bool allow_xml_control = false;
	idx_t max_threads = 1;
	// the columns the query reads (projection pushdown), in output order; ids past a reader's
	// columns are virtual (e.g. the row id of count(*)) and written as NULL
	vector<column_t> column_ids;
	idx_t MaxThreads() const override {
		return max_threads;
	}
};

// LOCAL (per-thread) state: streams ONE file at a time in O(record) memory. Holds a
// flat RecordStreamer, or a materialized record list for the (rare) IDoc-XML control
// path. `pending`/`field_cursor` let a record's fields span output chunks
// (sap_idoc_read_fields) without re-reading. Declaration order matters: `streamer`
// captures `handle`, so it is declared AFTER `handle` and destroyed first.
struct IdocLocalState : public LocalTableFunctionState {
	bool active = false;
	idx_t current_unit = 0;  // the unit being read
	idx_t unit_chunk = 0;    // chunks emitted from it so far
	std::string current_file;
	unique_ptr<FileHandle> handle;
	unique_ptr<erpl_idoc::RecordStreamer> streamer;
	erpl_idoc::ParsedIdoc xml_parsed;
	idx_t xml_cursor = 0;
	bool is_xml = false;
	erpl_idoc::IdocRecord pending;
	bool has_pending = false;
	idx_t field_cursor = 0;
	RecordSlicer slicer; // the pending record, classified once
};

// The projected columns of a scan: from the init input, or all `n` when none were pushed down.
inline vector<column_t> IdocProjection(const TableFunctionInitInput &input, idx_t n) {
	vector<column_t> ids(input.column_ids.begin(), input.column_ids.end());
	if (ids.empty()) {
		for (idx_t i = 0; i < n; i++) {
			ids.push_back(i);
		}
	}
	return ids;
}

// The setting erpl_idoc_split_bytes: a file of at least twice this size is read by several threads
// in ranges of about this size (0 = never split). The key is a string before DuckDB 2.0, an
// Identifier after.
namespace idoc_detail {
template <class C>
auto Setting(C &context, const std::string &key, Value &v, int) -> decltype(context.TryGetCurrentSetting(key, v)) {
	return context.TryGetCurrentSetting(key, v);
}
template <class C>
auto Setting(C &context, const std::string &key, Value &v, long)
    -> decltype(context.TryGetCurrentSetting(duckdb_compat::IdentifierType(key), v)) {
	return context.TryGetCurrentSetting(duckdb_compat::IdentifierType(key), v);
}
} // namespace idoc_detail

inline uint64_t IdocSplitBytes(ClientContext &context) {
	Value v;
	idoc_detail::Setting(context, "erpl_idoc_split_bytes", v, 0);
	return v.IsNull() ? 0 : static_cast<uint64_t>(std::max<int64_t>(v.GetValue<int64_t>(), 0));
}

// The setting erpl_idoc_split_threads: at most this many threads read the ranges of split files
// (0 = as many as DuckDB has). More threads help little once decoding is not the bottleneck, and
// every thread of an order-keeping sink (COPY, CREATE TABLE AS) buffers its share of the rows.
inline idx_t IdocSplitThreads(ClientContext &context) {
	Value v;
	idoc_detail::Setting(context, "erpl_idoc_split_threads", v, 0);
	return v.IsNull() ? 0 : static_cast<idx_t>(std::max<int64_t>(v.GetValue<int64_t>(), 0));
}

inline unique_ptr<GlobalTableFunctionState> MakeIdocGlobal(ClientContext &context, vector<std::string> files,
                                                           bool lenient, bool has_override,
                                                           erpl_idoc::Framing framing_override, bool allow_xml_control) {
	auto g = make_uniq<IdocGlobalState>();
	g->lenient = lenient;
	g->has_framing_override = has_override;
	g->framing_override = framing_override;
	g->allow_xml_control = allow_xml_control;
	g->files = std::move(files);
	// A large file is cut into ranges at control records, so each range holds whole IDocs and the
	// records keep their numbering. Not when lenient: it stops at damage, which ranges would skip.
	const uint64_t split = lenient ? 0 : IdocSplitBytes(context);
	auto &fs = FileSystem::GetFileSystem(context);
	for (idx_t f = 0; f < g->files.size(); f++) {
		vector<erpl_idoc::IdocRange> ranges;
		erpl_idoc::Framing framing = framing_override;
		unique_ptr<FileHandle> handle;
		if (split > 0) {
			// A file that cannot be opened here is read whole: the reader raises the error, with
			// its context, when it gets there.
			try {
				handle = fs.OpenFile(g->files[f], FileFlags::FILE_FLAGS_READ);
			} catch (std::exception &) {
				handle.reset();
			}
		}
		if (handle) {
			auto size = static_cast<uint64_t>(handle->GetFileSize());
			if (size >= 2 * split) {
				auto *h = handle.get();
				erpl_idoc::ByteSource src = [h](char *dst, size_t n) -> size_t {
					auto r = h->Read(reinterpret_cast<void *>(dst), n);
					return r > 0 ? static_cast<size_t>(r) : 0;
				};
				try {
					ranges = erpl_idoc::PlanIdocRanges(std::move(src), size, has_override, framing_override, split);
				} catch (std::exception &) {
					ranges.clear(); // read whole: the sequential reader reports what is wrong
				}
				if (!ranges.empty() && !has_override) {
					// the framing the planner detected, for the ranges' streamers
					handle->Seek(0);
					std::string head(erpl_idoc::CONTROL_RECORD_LEN + 5, '\0');
					auto got = handle->Read(reinterpret_cast<void *>(&head[0]), head.size());
					head.resize(got > 0 ? static_cast<size_t>(got) : 0);
					size_t skip = head.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
					framing = erpl_idoc::DetectFramingPrefix(head.data() + skip, head.size() - skip);
				}
			}
		}
		if (ranges.empty()) {
			g->units.push_back(IdocUnit {f});
		}
		for (auto &r : ranges) {
			g->units.push_back(IdocUnit {f, true, r, framing});
		}
	}
	idx_t nthreads = TaskScheduler::GetScheduler(context).NumberOfThreads();
	bool any_range = false;
	for (auto &u : g->units) {
		any_range |= u.range;
	}
	if (any_range) {
		auto cap = IdocSplitThreads(context);
		if (cap > 0) {
			nthreads = MinValue<idx_t>(nthreads, cap);
		}
	}
	g->max_threads = MaxValue<idx_t>(1, MinValue<idx_t>(g->units.empty() ? 1 : g->units.size(), nthreads));
	return std::move(g);
}

inline unique_ptr<LocalTableFunctionState> MakeIdocLocal() {
	return make_uniq<IdocLocalState>();
}

// Claim the next file from the global queue and open a streamer over it (or, for
// IDoc-XML control, materialize its control records). Returns false when the queue is
// drained. Constant memory: only a bounded read buffer is held per open file.
inline bool IdocOpenNextFile(ClientContext &context, IdocGlobalState &g, IdocLocalState &l) {
	idx_t idx = g.next_file.fetch_add(1);
	if (idx >= g.units.size()) {
		return false;
	}
	auto &unit = g.units[idx];
	l.current_unit = idx;
	l.unit_chunk = 0;
	l.current_file = g.files[unit.file];
	l.is_xml = false;
	l.xml_cursor = 0;
	l.field_cursor = 0;
	l.has_pending = false;
	l.streamer.reset();

	auto &fs = FileSystem::GetFileSystem(context);
	l.handle = fs.OpenFile(l.current_file, FileFlags::FILE_FLAGS_READ);
	if (unit.range) {
		// a range of a large file: read exactly its bytes, numbered from its bases
		l.handle->Seek(unit.bounds.start);
		auto left = std::make_shared<uint64_t>(unit.bounds.end - unit.bounds.start);
		auto *h = l.handle.get();
		erpl_idoc::ByteSource src = [left, h](char *dst, size_t n) -> size_t {
			size_t want = static_cast<size_t>(std::min<uint64_t>(n, *left));
			if (want == 0) {
				return 0;
			}
			auto r = h->Read(reinterpret_cast<void *>(dst), want);
			size_t got = r > 0 ? static_cast<size_t>(r) : 0;
			*left -= got;
			return got;
		};
		l.streamer = make_uniq<erpl_idoc::RecordStreamer>(std::move(src), unit.framing, false);
		l.streamer->StartAt(unit.bounds.base_document_key, unit.bounds.base_record_index, unit.bounds.start);
		l.active = true;
		return true;
	}

	// Peek a bounded prefix to detect IDoc-XML vs flat without reading the whole file.
	std::string prefix;
	prefix.resize(4096);
	auto got = l.handle->Read(reinterpret_cast<void *>(&prefix[0]), prefix.size());
	prefix.resize(got > 0 ? static_cast<size_t>(got) : 0);

	if (IdocLooksLikeXml(prefix)) {
		if (!g.allow_xml_control) {
			throw InvalidInputException("'%s' is IDoc-XML: use sap_idoc_read_xml(...) or sap_idoc_xml_to_records(...); "
			                            "this function operates on the flat form.",
			                            l.current_file);
		}
		l.xml_parsed = IdocParseXmlControl(prefix + IdocReadRemaining(*l.handle));
		l.is_xml = true;
		l.active = true;
		return true;
	}

	// Flat: a ByteSource that first drains the peeked prefix, then reads from the file.
	auto pre = std::make_shared<std::string>(std::move(prefix));
	auto pos = std::make_shared<size_t>(0);
	auto *handle_ptr = l.handle.get();
	erpl_idoc::ByteSource src = [pre, pos, handle_ptr](char *dst, size_t n) -> size_t {
		size_t left = pre->size() - *pos;
		if (left > 0) {
			size_t give = n < left ? n : left;
			memcpy(dst, pre->data() + *pos, give);
			*pos += give;
			return give;
		}
		auto r = handle_ptr->Read(reinterpret_cast<void *>(dst), n);
		return r > 0 ? static_cast<size_t>(r) : 0;
	};
	if (g.has_framing_override) {
		l.streamer = make_uniq<erpl_idoc::RecordStreamer>(std::move(src), g.framing_override, g.lenient);
	} else {
		l.streamer = make_uniq<erpl_idoc::RecordStreamer>(erpl_idoc::RecordStreamer::Auto(std::move(src), g.lenient));
	}
	l.active = true;
	return true;
}

// Ensure l.pending holds the next record, pulling from the current file's streamer and
// advancing to the next file as needed. Returns false when all files are drained.
// `can_switch` false: do not move on to the next unit -- a chunk then holds one unit's records,
// so its batch index (the unit's) orders it (perf plan phase 3b).
inline bool IdocPeek(ClientContext &context, IdocGlobalState &g, IdocLocalState &l, bool can_switch = true) {
	if (l.has_pending) {
		return true;
	}
	for (;;) {
		if (!l.active && (!can_switch || !IdocOpenNextFile(context, g, l))) {
			return false;
		}
		bool got;
		if (l.is_xml) {
			got = l.xml_cursor < l.xml_parsed.records.size();
			if (got) {
				l.pending = l.xml_parsed.records[l.xml_cursor++];
			}
		} else {
			// #66: a framing error names its file -- among a glob of files nobody could tell which
			try {
				got = l.streamer->Next(l.pending);
			} catch (Exception &) {
				throw;
			} catch (std::exception &e) {
				throw InvalidInputException("%s: %s", l.current_file, e.what());
			}
		}
		if (got) {
			l.has_pending = true;
			l.field_cursor = 0;
			return true;
		}
		l.active = false; // current file exhausted; grab the next
		if (!can_switch) {
			return false;
		}
	}
}

// A reader's batch index: the unit its chunk came from (IdocPeek keeps a chunk to one unit) and the
// chunk's number within it. With
// it DuckDB keeps file order under parallel reading -- a COPY of one file's records writes them in
// the file's order without an ORDER BY.
inline OperatorPartitionData IdocPartitionData(ClientContext &, TableFunctionGetPartitionInput &input) {
	if (input.partition_info.RequiresPartitionColumns()) {
		throw InternalException("erpl_idoc readers do not provide partition columns");
	}
	// one batch per chunk, ordered by (unit, chunk): an order-keeping sink (COPY, CREATE TABLE AS)
	// can then write each chunk as soon as the ones before it are written -- one batch per unit
	// would make it buffer a whole file's output
	auto &l = input.local_state->Cast<IdocLocalState>();
	return OperatorPartitionData((l.current_unit << 32) | (l.unit_chunk++ & 0xFFFFFFFFULL));
}

inline void IdocConsume(IdocLocalState &l) {
	l.has_pending = false;
	l.field_cursor = 0;
}

} // namespace duckdb
