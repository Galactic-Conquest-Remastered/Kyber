// Owns the console method records the engine's method table points at, so no caller can free them.

#include <Core/ConsoleMethodStore.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Kyber
{
namespace ConsoleMethodStore
{
namespace
{
// One persisted registration: its strings and the record array handed to the engine.
struct StoredGroup
{
    std::string group;
    std::vector<std::unique_ptr<std::string>> strings;
    std::unique_ptr<ConsoleMethod[]> methods;
};

std::mutex s_lock;
// Keyed by group, method names and handlers, so a repeated registration reuses its copy and the engine's
// pointer-based duplicate check keeps the table from growing.
std::map<std::string, std::unique_ptr<StoredGroup>> s_groups;

// Text of a C string, or empty for null.
std::string TextOf(const char* text)
{
    return text != nullptr ? std::string(text) : std::string();
}

// Identity of one registration call.
std::string KeyOf(const std::string& group, const ConsoleMethod* methods, int count)
{
    std::string key = group;
    for (int i = 0; i < count; ++i)
    {
        key += '\n';
        key += TextOf(methods[i].name);
        key += '@';
        key += std::to_string(reinterpret_cast<uintptr_t>(methods[i].fptr));
    }
    return key;
}

// Copies a string into the group's storage; null stays null.
const char* Keep(StoredGroup& stored, const char* text)
{
    if (text == nullptr)
    {
        return nullptr;
    }
    stored.strings.push_back(std::make_unique<std::string>(text));
    return stored.strings.back()->c_str();
}
} // namespace

ConsoleMethod* Persist(const char* groupName, const ConsoleMethod* methods, int count, const char** persistentGroup)
{
    *persistentGroup = groupName;
    if (methods == nullptr || count <= 0)
    {
        return const_cast<ConsoleMethod*>(methods);
    }

    std::lock_guard<std::mutex> lock(s_lock);
    const std::string group = TextOf(groupName);
    const std::string key = KeyOf(group, methods, count);
    auto found = s_groups.find(key);
    if (found == s_groups.end())
    {
        auto stored = std::make_unique<StoredGroup>();
        stored->group = group;
        stored->methods = std::make_unique<ConsoleMethod[]>(count);
        for (int i = 0; i < count; ++i)
        {
            stored->methods[i].fptr = methods[i].fptr;
            stored->methods[i].name = Keep(*stored, methods[i].name);
            stored->methods[i].groupName = nullptr;
            stored->methods[i].description = Keep(*stored, methods[i].description);
        }
        found = s_groups.emplace(key, std::move(stored)).first;
    }
    *persistentGroup = groupName != nullptr ? found->second->group.c_str() : nullptr;
    return found->second->methods.get();
}
} // namespace ConsoleMethodStore
} // namespace Kyber
