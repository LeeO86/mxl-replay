#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace replay
{
struct DomainInfo
{
    std::string path;
    std::string id;
    std::string label;
    bool mirror = false;
};

enum class DomainStatus
{
    Ready,
    Mismatch,
    Mirror,
    Failed
};

struct DomainResult
{
    DomainStatus status = DomainStatus::Failed;
    std::string message;
};

std::vector<DomainInfo> scanDomains(std::string const& root);
// The domain `id` that has the flow. Two directories can have one id (a mirror and its origin): the one
// with the flow is used, the origin when both have it.
std::optional<DomainInfo> resolveDomain(std::string const& root, std::string const& id, std::string const& flowId);
bool isMirrorDomain(std::string const& domainDir);
DomainResult ensureOutputDomain(std::string const& directory, std::string const& id, std::uint64_t historyNs);
// True when a process has a flow of this domain open for writing: MXL writers hold a shared lock on the flow's
// data file, readers none.
bool hasActiveWriter(std::string const& directory);
// Only with the own id, without other domains inside, and (true, logged) not while another process writes there.
bool removeOwnDomain(std::string const& directory, std::string const& id, std::string& error);
} // namespace replay
