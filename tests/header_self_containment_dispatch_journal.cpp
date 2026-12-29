/// \file header_self_containment_dispatch_journal.cpp
/// \brief Compiles the dispatch-journal header as a standalone translation unit.

#include <mt5bridge/dispatch/journal.hpp>

// Older clients obtained the complete admission contract from this path alone.
static_assert(sizeof(mt5bridge::OperationJournal) && sizeof(mt5bridge::DispatchAdmissionBarrier));

extern "C" int mt5bridge_probe_dispatch_journal_header() {
    return 0;
}
