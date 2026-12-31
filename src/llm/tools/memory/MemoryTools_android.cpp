/**
 * Android leftover TU. Host and Android both compile MemoryTools.cpp.
 * Keep the recall loader on the shared SQLite session store.
 */
#include "llm/tools/memory/MemoryTools.hpp"

#include "llm/chat_session_store.hpp"

namespace media::llm::path::detail {

bool load_global_memory_document(nlohmann::json& out_document)
{
    out_document = nlohmann::json::object();
    bool found = false;
    std::string err;
    nlohmann::json doc;
    if (!media::llm::chat_sessions::load_global_memory_document(doc, found, err))
        return true; // treat unreadable as empty (recall stays soft)
    if (found && doc.is_object())
        out_document = std::move(doc);
    return true;
}

} // namespace media::llm::path::detail
