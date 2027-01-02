#include "llm/sqlite_session_store.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using media::llm::chat_sessions::SessionDocumentKind;
using media::llm::chat_sessions::SessionDocumentStore;
using media::llm::chat_sessions::SqliteSessionStore;
using media::llm::chat_sessions::log_key;
using media::llm::chat_sessions::memory_key;
using media::llm::chat_sessions::transcript_key;

namespace {

int g_fails = 0;

void expect(bool ok, const std::string& message)
{
    if (ok)
        return;
    ++g_fails;
    std::cerr << "FAIL " << message << "\n";
}

void exercise_store(SessionDocumentStore& store, const std::string& label)
{
    std::string err;
    nlohmann::json transcript{
        {"id", "sess-1"},
        {"title", "Hello"},
        {"createdAt", 1},
        {"updatedAt", 2},
        {"entries", nlohmann::json::array()},
    };
    expect(store.save(transcript_key("sess-1"), transcript, err), label + " save transcript " + err);

    nlohmann::json memory{
        {"id", "sess-1"},
        {"title", "chat-session"},
        {"memory_state", {{"items", nlohmann::json::array()}}},
        {"events", nlohmann::json::array()},
    };
    expect(store.save(memory_key("sess-1"), memory, err), label + " save memory " + err);

    nlohmann::json journal{
        {"schema_version", "1"},
        {"kind", "session_journal"},
        {"session_id", "sess-1"},
        {"entries", nlohmann::json::array({nlohmann::json{{"kind", "tool"}, {"tool", "read"}}})},
    };
    expect(store.save(log_key("sess-1", "journal"), journal, err), label + " save journal " + err);

    nlohmann::json loaded;
    bool found = false;
    expect(store.load(transcript_key("sess-1"), loaded, found, err) && found && loaded.value("title", "") == "Hello",
           label + " load transcript");
    expect(store.load(memory_key("sess-1"), loaded, found, err) && found && loaded.value("id", "") == "sess-1",
           label + " load memory");
    expect(store.load(log_key("sess-1", "journal"), loaded, found, err) && found && loaded.contains("entries")
               && loaded["entries"].is_array() && loaded["entries"].size() == 1,
           label + " load journal");

    std::vector<std::string> ids;
    expect(store.list_ids(SessionDocumentKind::Transcript, {}, ids, err) && ids.size() == 1 && ids[0] == "sess-1",
           label + " list transcripts");
    expect(store.list_ids(SessionDocumentKind::Memory, {}, ids, err) && ids.size() == 1 && ids[0] == "sess-1",
           label + " list memory");
    expect(store.list_ids(SessionDocumentKind::Log, "sess-1", ids, err) && ids.size() == 1 && ids[0] == "journal",
           label + " list logs");

    expect(store.load(transcript_key("missing"), loaded, found, err) && !found, label + " missing transcript");

    expect(store.remove_session("sess-1", err), label + " remove session " + err);
    expect(store.load(transcript_key("sess-1"), loaded, found, err) && !found, label + " transcript gone");
    expect(store.load(memory_key("sess-1"), loaded, found, err) && !found, label + " memory gone");
    expect(store.load(log_key("sess-1", "journal"), loaded, found, err) && !found, label + " journal gone");
}

} // namespace

int main()
{
    const fs::path root = fs::temp_directory_path() / "pm-llm-session-store-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    SqliteSessionStore sqlite(root / "chat-sessions.sqlite");
    expect(sqlite.ready() || sqlite.open_error().empty(), "sqlite construct");
    exercise_store(sqlite, "sqlite");

    nlohmann::json transcript{
        {"id", "sess-dump"},
        {"title", "Dump Me"},
        {"createdAt", 1},
        {"updatedAt", 2},
        {"entries", nlohmann::json::array()},
    };
    std::string err;
    expect(sqlite.save(transcript_key("sess-dump"), transcript, err), "sqlite save dump transcript " + err);
    {
        std::vector<nlohmann::json> listed;
        expect(sqlite.list_transcript_meta(listed, err) && listed.size() == 1
                   && listed[0].value("id", "") == "sess-dump"
                   && listed[0].value("title", "") == "Dump Me",
               "sqlite list transcript meta from summary " + err);
    }
    const fs::path dump_dir = root / "dump";
    expect(sqlite.dump_session("sess-dump", dump_dir, err), "sqlite dump session " + err);
    expect(fs::exists(dump_dir / "sess-dump" / "transcript.json"), "sqlite dump wrote transcript.json");
    {
        std::ifstream dumped(dump_dir / "sess-dump" / "transcript.json");
        nlohmann::json dumped_json = nlohmann::json::parse(dumped, nullptr, false);
        expect(dumped_json.is_object() && dumped_json.value("title", "") == "Dump Me", "sqlite dump transcript json");
    }
    {
        std::ofstream stale(dump_dir / "sess-dump" / "stale.json");
        stale << "{\"stale\":true}";
    }
    transcript["title"] = "Dump Again";
    expect(sqlite.save(transcript_key("sess-dump"), transcript, err), "sqlite save dump overwrite " + err);
    expect(sqlite.dump_session("sess-dump", dump_dir, err), "sqlite dump overwrite " + err);
    expect(!fs::exists(dump_dir / "sess-dump" / "stale.json"), "sqlite dump overwrite removes stale files");
    std::ifstream dumped_again(dump_dir / "sess-dump" / "transcript.json");
    nlohmann::json dumped_again_json = nlohmann::json::parse(dumped_again, nullptr, false);
    expect(dumped_again_json.is_object() && dumped_again_json.value("title", "") == "Dump Again",
           "sqlite dump overwrite transcript json");

    nlohmann::json global_memory{
        {"memory_state", {{"hometown", "LisbonHarbor"}}},
        {"memory_items", {{"hometown", {{"value", "LisbonHarbor"}}}}},
        {"updated_at", "2026-07-01T00:02:00Z"},
    };
    expect(sqlite.save(memory_key("global"), global_memory, err), "sqlite save global memory " + err);
    nlohmann::json loaded_global;
    bool found_global = false;
    expect(sqlite.load(memory_key("global"), loaded_global, found_global, err) && found_global
               && loaded_global["memory_state"].value("hometown", "") == "LisbonHarbor",
           "sqlite load global memory");
    expect(sqlite.dump_session("global", dump_dir, err), "sqlite dump global memory " + err);
    expect(fs::exists(dump_dir / "global" / "memory.json"), "sqlite dump wrote global memory.json");

    fs::remove_all(root, ec);
    if (g_fails) {
        std::cerr << g_fails << " checks failed\n";
        return 1;
    }
    std::cout << "session document store checks passed\n";
    return 0;
}
