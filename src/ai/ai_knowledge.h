#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // Extracts lowercase ASCII words and Chinese 2-grams for indexing and querying.
  std::vector<std::string> aiKnowledgeTerms(std::string_view text);

  // Local text index whose matching excerpts are injected into the system prompt.
  class AiKnowledgeIndex {
  public:
    void rebuild(const std::vector<std::string>& directories);
    // Returns up to `limit` matching excerpts formatted for the system prompt; empty when nothing matches.
    std::string contextFor(std::string_view query, std::size_t limit = 5) const;
    std::size_t chunkCount() const noexcept { return m_chunks.size(); }

  private:
    struct Chunk {
      std::string path;
      std::string text;
      std::vector<std::string> terms;
    };
    std::vector<Chunk> m_chunks;
  };

} // namespace luciole::ai
