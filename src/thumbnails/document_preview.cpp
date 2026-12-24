#include "thumbnails/document_preview.h"

#include "fs/directory_entries.h"
#include "fs/file_metadata.h"
#include "fs/gio_ptr.h"
#include "i18n/i18n.h"
#include "imaging/image_limits.h"
#include "imaging/raster_decoder.h"
#include "render/core/image_decoder.h"
#include "thumbnails/file_icon_cache.h"

#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <functional>
#include <glib/gstdio.h>
#include <libxml/HTMLparser.h>
#include <libxml/HTMLtree.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <map>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
  constexpr std::size_t kMaxDocumentChars = 16000;
  constexpr std::size_t kMaxDocumentLines = 300;
  constexpr std::size_t kMaxDocumentFileBytes = 64U * 1024U * 1024U;
  constexpr std::size_t kMaxZipTextBytes = 16U * 1024U * 1024U;
  constexpr std::size_t kMaxPdfImageBytes = 64U * 1024U * 1024U;

  std::string lowerExtension(std::string_view name) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size()) {
      return {};
    }
    std::string result;
    for (const char ch : name.substr(dot + 1)) {
      if (!g_ascii_isalnum(ch)) {
        return {};
      }
      result.push_back(static_cast<char>(g_ascii_tolower(ch)));
    }
    return result;
  }

  std::string lowerAscii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char ch : text) {
      result.push_back(static_cast<char>(g_ascii_tolower(ch)));
    }
    return result;
  }

  bool isAudioExtension(std::string_view ext) {
    static constexpr std::array<std::string_view, 19> extensions{"mp3", "flac", "wav", "ogg",  "oga", "opus", "m4a",
                                                                 "aac", "wma",  "mid", "midi", "ape", "wv",   "aiff",
                                                                 "aif", "mka",  "ac3", "dts",  "amr"};
    return std::ranges::find(extensions, ext) != extensions.end();
  }

  bool isVideoExtension(std::string_view ext) {
    static constexpr std::array<std::string_view, 22> extensions{"mp4", "m4v",  "mkv", "webm", "avi", "mov",
                                                                 "wmv", "flv",  "mpg", "mpeg", "ts",  "m2ts",
                                                                 "mts", "3gp",  "3g2", "ogv",  "vob", "asf",
                                                                 "rm",  "rmvb", "m2v", "mxf"};
    return std::ranges::find(extensions, ext) != extensions.end();
  }

  bool isPlainTextExtension(std::string_view ext) {
    static constexpr std::array<std::string_view, 14> extensions{"txt", "md",   "markdown", "log",  "json",
                                                                 "xml", "yaml", "yml",      "toml", "ini",
                                                                 "cfg", "conf", "csv",      "tsv"};
    return std::ranges::find(extensions, ext) != extensions.end();
  }

  // Limits the preview text while keeping UTF-8 sequences intact and normalising Word/DOS control characters.
  class TextSink {
  public:
    bool empty() const { return text.empty(); }
    bool full() const { return truncated || lines > kMaxDocumentLines; }

    void appendUnicode(gunichar ch) {
      if (full()) {
        return;
      }
      if (ch == '\r' || ch == 0x0b || ch == 0x0c) {
        ch = '\n';
      } else if (ch == 0x07 || ch == 0x09) {
        ch = '\t';
      } else if (ch < 0x20 && ch != '\n') {
        return;
      }
      if (ch == '\n') {
        if (lines >= kMaxDocumentLines) {
          truncated = true;
          return;
        }
        ++lines;
      }
      char encoded[8];
      const int length = g_unichar_to_utf8(ch, encoded);
      appendBytes(std::string_view(encoded, static_cast<std::size_t>(length)));
    }

    void append(std::string_view value) {
      for (std::size_t i = 0; i < value.size() && !full();) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte < 0x80) {
          appendUnicode(byte);
          ++i;
          continue;
        }
        const std::size_t length = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
        const std::size_t take = i + length <= value.size() ? length : 1;
        appendBytes(value.substr(i, take));
        i += take;
      }
    }

    // Collapses runs of whitespace, as HTML and XHTML chapters contain indentation between tags.
    void appendCollapsed(std::string_view value) {
      bool pendingSpace = false;
      for (std::size_t i = 0; i < value.size() && !full();) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f') {
          pendingSpace = !text.empty() && text.back() != '\n' && text.back() != ' ';
          ++i;
          continue;
        }
        if (pendingSpace) {
          appendBytes(" ");
          pendingSpace = false;
        }
        if (byte < 0x80) {
          appendUnicode(byte);
          ++i;
          continue;
        }
        const std::size_t length = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
        const std::size_t take = i + length <= value.size() ? length : 1;
        appendBytes(value.substr(i, take));
        i += take;
      }
    }

    void paragraphBreak() {
      if (text.empty() || text.back() == '\n') {
        return;
      }
      appendUnicode('\n');
    }

    std::string text;
    bool truncated = false;
    std::size_t lines = 0;

  private:
    void appendBytes(std::string_view bytes) {
      if (full()) {
        return;
      }
      if (text.size() + bytes.size() > kMaxDocumentChars) {
        const std::size_t room = kMaxDocumentChars - text.size();
        std::size_t take = room;
        while (take > 0 && take < bytes.size() && (static_cast<unsigned char>(bytes[take]) & 0xC0U) == 0x80U) {
          --take;
        }
        text.append(bytes.substr(0, take));
        truncated = true;
        return;
      }
      text.append(bytes);
    }
  };

  struct FileDescriptor {
    int fd = -1;
    ~FileDescriptor() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  };

  std::string statStamp(const struct stat& s) {
    return std::format(
        "{}:{}:{}:{}:{}:{}:{}", s.st_dev, s.st_ino, s.st_size, s.st_mtim.tv_sec, s.st_mtim.tv_nsec, s.st_ctim.tv_sec,
        s.st_ctim.tv_nsec
    );
  }

  bool matchesEntry(const luciole::DirectoryEntry& entry, const struct stat& info) {
    return (!entry.size || *entry.size == static_cast<std::uint64_t>(info.st_size))
        && (!entry.modifiedSeconds || *entry.modifiedSeconds == static_cast<std::uint64_t>(info.st_mtim.tv_sec));
  }

  enum class FileCheck { Ok, Changed, Failed };
  FileCheck
  checkNativeFile(const luciole::DirectoryEntry& entry, const std::string& path, struct stat* before = nullptr) {
    struct stat info{};
    if (::lstat(path.c_str(), &info) < 0) {
      return FileCheck::Failed;
    }
    if (!S_ISREG(info.st_mode) || (before && info.st_ino != before->st_ino)) {
      return FileCheck::Failed;
    }
    if (!matchesEntry(entry, info) || (before && statStamp(info) != statStamp(*before))) {
      return FileCheck::Changed;
    }
    return FileCheck::Ok;
  }

  std::optional<std::vector<std::uint8_t>> readFileLimited(const std::string& path, std::size_t limit) {
    FileDescriptor file{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    struct stat info{};
    if (file.fd < 0
        || ::fstat(file.fd, &info) < 0
        || !S_ISREG(info.st_mode)
        || static_cast<std::uint64_t>(info.st_size) > limit) {
      return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(info.st_size));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto count = ::read(file.fd, bytes.data() + offset, bytes.size() - offset);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return std::nullopt;
      }
      offset += static_cast<std::size_t>(count);
    }
    return bytes;
  }

  // ---- ZIP-backed office/epub text extraction ------------------------------------------------------------

  using ZipFiles = std::map<std::string, std::string>;

  bool readZipEntries(
      const std::string& path, ZipFiles& files, const std::function<bool(std::string_view)>& wanted,
      GCancellable* cancel
  ) {
    struct archive* archive = archive_read_new();
    if (!archive) {
      return false;
    }
    archive_read_support_format_zip(archive);
    archive_read_support_filter_all(archive);
    bool ok = archive_read_open_filename(archive, path.c_str(), 64U * 1024U) == ARCHIVE_OK;
    if (!ok) {
      archive_read_free(archive);
      return false;
    }
    archive_entry* entry = nullptr;
    while (archive_read_next_header(archive, &entry) == ARCHIVE_OK) {
      if (g_cancellable_is_cancelled(cancel)) {
        ok = false;
        break;
      }
      const char* rawName = archive_entry_pathname(entry);
      if (!rawName) {
        continue;
      }
      std::string name(rawName);
      while (!name.empty() && name.front() == '/') {
        name.erase(0, 1);
      }
      if (name.empty() || name.back() == '/' || archive_entry_filetype(entry) != AE_IFREG || !wanted(name)) {
        continue;
      }
      std::string data;
      std::array<char, 64U * 1024U> buffer{};
      bool tooLarge = false;
      for (;;) {
        const auto count = archive_read_data(archive, buffer.data(), buffer.size());
        if (count < 0 || data.size() + static_cast<std::size_t>(count) > kMaxZipTextBytes) {
          tooLarge = true;
          break;
        }
        if (count == 0) {
          break;
        }
        data.append(buffer.data(), static_cast<std::size_t>(count));
      }
      if (!tooLarge) {
        files.emplace(std::move(name), std::move(data));
      }
    }
    archive_read_close(archive);
    archive_read_free(archive);
    return ok;
  }

  const std::string* findZipEntry(const ZipFiles& files, std::string_view name) {
    const auto exact = files.find(std::string(name));
    if (exact != files.end()) {
      return &exact->second;
    }
    for (const auto& [key, value] : files) {
      if (g_ascii_strcasecmp(key.c_str(), std::string(name).c_str()) == 0) {
        return &value;
      }
    }
    return nullptr;
  }

  struct XmlDoc {
    xmlDocPtr doc = nullptr;
    ~XmlDoc() {
      if (doc) {
        xmlFreeDoc(doc);
      }
    }
  };
  XmlDoc parseXml(std::string_view data) {
    return {xmlReadMemory(
        data.data(), static_cast<int>(data.size()), nullptr, "UTF-8",
        XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_COMPACT
    )};
  }
  XmlDoc parseHtml(std::string_view data) {
    return {htmlReadMemory(
        data.data(), static_cast<int>(data.size()), nullptr, "UTF-8",
        HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET | HTML_PARSE_IGNORE_ENC
    )};
  }

  const char* nodeName(xmlNode* node) {
    return node && node->type == XML_ELEMENT_NODE ? reinterpret_cast<const char*>(node->name) : "";
  }

  std::optional<std::string> attribute(xmlNode* node, const char* name) {
    xmlChar* value = xmlGetProp(node, reinterpret_cast<const xmlChar*>(name));
    if (!value) {
      return std::nullopt;
    }
    std::string result(reinterpret_cast<const char*>(value));
    xmlFree(value);
    return result;
  }

  void collectElements(xmlNode* node, const char* name, const std::function<void(xmlNode*)>& visit) {
    if (!node) {
      return;
    }
    if (node->type == XML_ELEMENT_NODE && std::strcmp(nodeName(node), name) == 0) {
      visit(node);
    }
    for (xmlNode* child = node->children; child; child = child->next) {
      collectElements(child, name, visit);
    }
  }

  xmlNode* firstElement(xmlNode* node, const char* name) {
    xmlNode* found = nullptr;
    collectElements(node, name, [&found](xmlNode* match) {
      if (!found) {
        found = match;
      }
    });
    return found;
  }

  void appendXmlTextNode(xmlNode* node, TextSink& sink) {
    xmlChar* content = xmlNodeGetContent(node);
    if (content) {
      sink.append(reinterpret_cast<const char*>(content));
      xmlFree(content);
    }
  }

  // WordprocessingML: paragraphs separate lines; runs hold text/tab/break nodes.
  void walkDocx(xmlNode* node, TextSink& sink) {
    if (!node || sink.full()) {
      return;
    }
    if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
      // Text lives in w:t nodes; whitespace between elements is document formatting.
      return;
    }
    if (node->type != XML_ELEMENT_NODE) {
      for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
        walkDocx(child, sink);
      }
      return;
    }
    const char* name = nodeName(node);
    if (std::strcmp(name, "del") == 0 || std::strcmp(name, "delText") == 0 || std::strcmp(name, "instrText") == 0) {
      return;
    }
    if (std::strcmp(name, "t") == 0) {
      appendXmlTextNode(node, sink);
      return;
    }
    if (std::strcmp(name, "tab") == 0) {
      sink.append("\t");
      return;
    }
    if (std::strcmp(name, "br") == 0 || std::strcmp(name, "cr") == 0) {
      sink.append("\n");
      return;
    }
    for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
      walkDocx(child, sink);
    }
    if (std::strcmp(name, "p") == 0) {
      sink.paragraphBreak();
    } else if (std::strcmp(name, "tc") == 0) {
      sink.append(" | ");
    }
  }

  bool whitespaceOnly(const char* text) {
    if (!text) {
      return true;
    }
    for (; *text; ++text) {
      if (static_cast<unsigned char>(*text) >= 0x80
          || (*text != ' ' && *text != '\t' && *text != '\n' && *text != '\r')) {
        return false;
      }
    }
    return true;
  }

  // OpenDocument text: paragraphs and headings; text:s/tab/line-break carry spacing.
  void walkOdt(xmlNode* node, TextSink& sink, bool inText = false) {
    if (!node || sink.full()) {
      return;
    }
    if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
      if (node->content && (inText || !whitespaceOnly(reinterpret_cast<const char*>(node->content)))) {
        sink.append(reinterpret_cast<const char*>(node->content));
      }
      return;
    }
    if (node->type != XML_ELEMENT_NODE) {
      for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
        walkOdt(child, sink, inText);
      }
      return;
    }
    const char* name = nodeName(node);
    if (std::strcmp(name, "annotation") == 0 || std::strcmp(name, "tracked-changes") == 0) {
      return;
    }
    const bool textual = inText
        || std::strcmp(name, "p") == 0
        || std::strcmp(name, "h") == 0
        || std::strcmp(name, "span") == 0
        || std::strcmp(name, "a") == 0
        || std::strcmp(name, "link") == 0;
    if (std::strcmp(name, "s") == 0) {
      const auto count = attribute(node, "c");
      int parsed = 1;
      if (count) {
        const char* begin = count->c_str();
        const char* end = begin + count->size();
        if (std::from_chars(begin, end, parsed).ec != std::errc{}) {
          parsed = 1;
        }
      }
      const int spaces = std::clamp(parsed, 1, 64);
      for (int i = 0; i < spaces; ++i) {
        sink.append(" ");
      }
      return;
    }
    if (std::strcmp(name, "tab") == 0) {
      sink.append("\t");
      return;
    }
    if (std::strcmp(name, "line-break") == 0) {
      sink.append("\n");
      return;
    }
    for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
      walkOdt(child, sink, textual);
    }
    if (std::strcmp(name, "p") == 0 || std::strcmp(name, "h") == 0) {
      sink.paragraphBreak();
    }
  }

  bool isHtmlBlock(std::string_view name) {
    static constexpr std::array<std::string_view, 35> blocks{
        "address",    "article", "aside",  "blockquote", "dd",  "div", "dl", "dt",  "fieldset",
        "figcaption", "figure",  "footer", "form",       "h1",  "h2",  "h3", "h4",  "h5",
        "h6",         "header",  "li",     "main",       "nav", "ol",  "p",  "pre", "section",
        "table",      "td",      "th",     "tr",         "ul",  "hr",  "br", "body"
    };
    return std::ranges::find(blocks, name) != blocks.end();
  }

  void appendHtmlText(std::string_view value, TextSink& sink, bool& pendingSpace) {
    for (std::size_t i = 0; i < value.size() && !sink.full();) {
      const auto byte = static_cast<unsigned char>(value[i]);
      if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f') {
        pendingSpace = !sink.text.empty() && sink.text.back() != '\n' && sink.text.back() != ' ';
        ++i;
        continue;
      }
      if (pendingSpace) {
        sink.append(" ");
        pendingSpace = false;
      }
      if (byte < 0x80) {
        sink.appendUnicode(byte);
        ++i;
        continue;
      }
      const std::size_t length = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
      const std::size_t take = i + length <= value.size() ? length : 1;
      sink.append(value.substr(i, take));
      i += take;
    }
  }

  void walkHtml(xmlNode* node, TextSink& sink, bool& pendingSpace) {
    if (!node || sink.full()) {
      return;
    }
    if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
      if (node->content) {
        appendHtmlText(reinterpret_cast<const char*>(node->content), sink, pendingSpace);
      }
      return;
    }
    if (node->type != XML_ELEMENT_NODE) {
      for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
        walkHtml(child, sink, pendingSpace);
      }
      return;
    }
    const std::string name = lowerAscii(nodeName(node));
    if (name == "head"
        || name == "script"
        || name == "style"
        || name == "noscript"
        || name == "svg"
        || name == "title") {
      return;
    }
    if (name == "br") {
      sink.append("\n");
      pendingSpace = false;
      return;
    }
    if (name == "hr") {
      sink.paragraphBreak();
      pendingSpace = false;
      return;
    }
    if (name == "li") {
      sink.paragraphBreak();
      sink.append("• ");
      pendingSpace = false;
    }
    for (xmlNode* child = node->children; child && !sink.full(); child = child->next) {
      walkHtml(child, sink, pendingSpace);
    }
    if (isHtmlBlock(name)) {
      sink.paragraphBreak();
      pendingSpace = false;
    }
  }

  std::string resolveZipPath(std::string_view baseDir, std::string_view href) {
    const auto cut = href.find_first_of("#?");
    if (cut != std::string_view::npos) {
      href = href.substr(0, cut);
    }
    std::string unescaped;
    {
      const std::string raw(href);
      const luciole::GString decoded(g_uri_unescape_string(raw.c_str(), nullptr));
      unescaped = decoded ? decoded.get() : raw;
    }
    std::string combined;
    if (!baseDir.empty()) {
      combined.append(baseDir);
      combined.push_back('/');
    }
    combined.append(unescaped);
    std::vector<std::string> parts;
    std::size_t pos = 0;
    while (pos <= combined.size()) {
      const auto slash = combined.find('/', pos);
      const auto end = slash == std::string::npos ? combined.size() : slash;
      const std::string_view part(combined.data() + pos, end - pos);
      if (part == "..") {
        if (!parts.empty()) {
          parts.pop_back();
        }
      } else if (!part.empty() && part != ".") {
        parts.emplace_back(part);
      }
      if (slash == std::string::npos) {
        break;
      }
      pos = slash + 1;
    }
    std::string result;
    for (const auto& part : parts) {
      if (!result.empty()) {
        result.push_back('/');
      }
      result.append(part);
    }
    return result;
  }

  std::string parentDirectory(std::string_view path) {
    const auto slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string{} : std::string(path.substr(0, slash));
  }

  bool extractDocxText(const std::string& path, TextSink& sink, GCancellable* cancel) {
    ZipFiles files;
    if (!readZipEntries(
            path, files,
            [](std::string_view name) {
              return g_ascii_strcasecmp(std::string(name).c_str(), "word/document.xml") == 0;
            },
            cancel
        )) {
      return false;
    }
    const std::string* document = findZipEntry(files, "word/document.xml");
    if (!document) {
      return false;
    }
    const XmlDoc parsed = parseXml(*document);
    if (!parsed.doc) {
      return false;
    }
    walkDocx(xmlDocGetRootElement(parsed.doc), sink);
    return true;
  }

  bool extractOdtText(const std::string& path, TextSink& sink, GCancellable* cancel) {
    ZipFiles files;
    if (!readZipEntries(
            path, files,
            [](std::string_view name) { return g_ascii_strcasecmp(std::string(name).c_str(), "content.xml") == 0; },
            cancel
        )) {
      return false;
    }
    const std::string* content = findZipEntry(files, "content.xml");
    if (!content) {
      return false;
    }
    const XmlDoc parsed = parseXml(*content);
    if (!parsed.doc) {
      return false;
    }
    walkOdt(xmlDocGetRootElement(parsed.doc), sink);
    return true;
  }

  bool extractEpubText(const std::string& path, TextSink& sink, GCancellable* cancel) {
    ZipFiles files;
    if (!readZipEntries(
            path, files,
            [](std::string_view name) {
              const auto ext = lowerExtension(name);
              return ext == "xml" || ext == "opf" || ext == "xhtml" || ext == "html" || ext == "htm";
            },
            cancel
        )) {
      return false;
    }
    if (files.empty()) {
      return false;
    }
    std::string opfPath;
    if (const std::string* container = findZipEntry(files, "META-INF/container.xml")) {
      const XmlDoc parsed = parseXml(*container);
      if (parsed.doc) {
        if (xmlNode* rootFile = firstElement(xmlDocGetRootElement(parsed.doc), "rootfile")) {
          if (const auto fullPath = attribute(rootFile, "full-path")) {
            opfPath = *fullPath;
          }
        }
      }
    }

    std::vector<std::string> documents;
    if (!opfPath.empty()) {
      if (const std::string* opf = findZipEntry(files, opfPath)) {
        const XmlDoc parsed = parseXml(*opf);
        if (parsed.doc) {
          struct ManifestItem {
            std::string id, href, mediaType;
          };
          std::vector<ManifestItem> manifest;
          collectElements(xmlDocGetRootElement(parsed.doc), "item", [&manifest](xmlNode* node) {
            const auto id = attribute(node, "id");
            const auto href = attribute(node, "href");
            if (id && href) {
              manifest.push_back({*id, *href, attribute(node, "media-type").value_or("")});
            }
          });
          const auto baseDir = parentDirectory(opfPath);
          std::vector<std::string> spineIds;
          collectElements(xmlDocGetRootElement(parsed.doc), "itemref", [&spineIds](xmlNode* node) {
            if (const auto idref = attribute(node, "idref")) {
              spineIds.push_back(*idref);
            }
          });
          if (!spineIds.empty()) {
            for (const auto& id : spineIds) {
              const auto found =
                  std::ranges::find_if(manifest, [&id](const ManifestItem& item) { return item.id == id; });
              if (found == manifest.end()) {
                continue;
              }
              const auto ext = lowerExtension(found->href);
              if (found->mediaType.contains("html") || ext == "xhtml" || ext == "html" || ext == "htm") {
                documents.push_back(resolveZipPath(baseDir, found->href));
              }
            }
          }
          if (documents.empty()) {
            for (const auto& item : manifest) {
              const auto ext = lowerExtension(item.href);
              if (item.mediaType.contains("html") || ext == "xhtml" || ext == "html" || ext == "htm") {
                documents.push_back(resolveZipPath(baseDir, item.href));
              }
            }
          }
        }
      }
    }
    if (documents.empty()) {
      for (const auto& [name, value] : files) {
        const auto ext = lowerExtension(name);
        if (ext == "xhtml" || ext == "html" || ext == "htm") {
          documents.push_back(name);
        }
      }
    }

    bool extracted = false;
    for (const auto& document : documents) {
      if (sink.full() || g_cancellable_is_cancelled(cancel)) {
        break;
      }
      const std::string* content = findZipEntry(files, document);
      if (!content) {
        continue;
      }
      const XmlDoc parsed = parseHtml(*content);
      if (!parsed.doc) {
        continue;
      }
      sink.paragraphBreak();
      bool pendingSpace = false;
      walkHtml(xmlDocGetRootElement(parsed.doc), sink, pendingSpace);
      sink.paragraphBreak();
      extracted = true;
    }
    return extracted;
  }

  // ---- Legacy Word (.doc) binary extraction -------------------------------------------------------------

  template <typename T> T little(const std::uint8_t* p);
  template <> std::uint16_t little<std::uint16_t>(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<unsigned>(p[1]) << 8));
  }
  template <> std::uint32_t little<std::uint32_t>(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8)
        | (static_cast<std::uint32_t>(p[2]) << 16)
        | (static_cast<std::uint32_t>(p[3]) << 24);
  }
  template <> std::uint64_t little<std::uint64_t>(const std::uint8_t* p) {
    return static_cast<std::uint64_t>(little<std::uint32_t>(p))
        | (static_cast<std::uint64_t>(little<std::uint32_t>(p + 4)) << 32);
  }

  class CompoundFile {
  public:
    bool open(const std::vector<std::uint8_t>& data) {
      static constexpr std::array<std::uint8_t, 8> signature{0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
      if (data.size() < 512 || std::memcmp(data.data(), signature.data(), signature.size()) != 0) {
        return false;
      }
      m_data = &data;
      const unsigned shift = little<std::uint16_t>(data.data() + 0x1E);
      if (shift < 9 || shift > 12) {
        return false;
      }
      m_sectorSize = 1U << shift;
      const std::uint32_t numFat = little<std::uint32_t>(data.data() + 0x2C);
      const std::uint32_t firstDir = little<std::uint32_t>(data.data() + 0x30);
      m_miniCutoff = little<std::uint32_t>(data.data() + 0x38);
      const std::uint32_t firstMiniFat = little<std::uint32_t>(data.data() + 0x3C);
      const std::uint32_t firstDifat = little<std::uint32_t>(data.data() + 0x44);
      const std::uint32_t numDifat = little<std::uint32_t>(data.data() + 0x48);

      std::vector<std::uint32_t> fatSectors;
      for (unsigned i = 0; i < 109; ++i) {
        const auto sector = little<std::uint32_t>(data.data() + 0x4C + 4 * i);
        if (sector < 0xFFFFFFFAU) {
          fatSectors.push_back(sector);
        }
      }
      const unsigned perSector = m_sectorSize / 4;
      std::uint32_t difatSector = firstDifat;
      for (std::uint32_t i = 0; i < numDifat && difatSector < 0xFFFFFFFAU; ++i) {
        const std::uint64_t offset = (static_cast<std::uint64_t>(difatSector) + 1) * m_sectorSize;
        if (offset + m_sectorSize > data.size()) {
          break;
        }
        for (unsigned j = 0; j + 1 < perSector; ++j) {
          const auto sector = little<std::uint32_t>(data.data() + offset + 4 * j);
          if (sector < 0xFFFFFFFAU) {
            fatSectors.push_back(sector);
          }
        }
        difatSector = little<std::uint32_t>(data.data() + offset + 4 * (perSector - 1));
      }
      if (fatSectors.size() > numFat) {
        fatSectors.resize(numFat);
      }
      m_fat.clear();
      for (const auto sector : fatSectors) {
        const std::uint64_t offset = (static_cast<std::uint64_t>(sector) + 1) * m_sectorSize;
        if (offset + m_sectorSize > data.size()) {
          continue;
        }
        for (unsigned j = 0; j < perSector; ++j) {
          m_fat.push_back(little<std::uint32_t>(data.data() + offset + 4 * j));
        }
      }
      if (m_fat.empty()) {
        return false;
      }

      const auto directory = readChain(firstDir, 0, false);
      for (std::size_t offset = 0; offset + 128 <= directory.size(); offset += 128) {
        const std::uint8_t* raw = directory.data() + offset;
        const std::uint8_t type = raw[0x42];
        if (type == 0) {
          continue;
        }
        const std::uint16_t nameLength = little<std::uint16_t>(raw + 0x40);
        std::string name;
        for (std::uint16_t i = 0; i + 1 < nameLength && i + 1 < 64; i += 2) {
          const std::uint16_t unit = little<std::uint16_t>(raw + i);
          if (unit == 0) {
            break;
          }
          char encoded[4];
          const int length = g_unichar_to_utf8(unit, encoded);
          name.append(encoded, static_cast<std::size_t>(length));
        }
        Entry entry;
        entry.type = type;
        entry.name = std::move(name);
        entry.start = little<std::uint32_t>(raw + 0x74);
        entry.size = m_sectorSize == 512 ? little<std::uint32_t>(raw + 0x78) : little<std::uint64_t>(raw + 0x78);
        if (entry.type == 2 || entry.type == 5) {
          m_entries.push_back(std::move(entry));
        }
      }
      const auto root = std::ranges::find_if(m_entries, [](const Entry& entry) { return entry.type == 5; });
      if (root == m_entries.end()) {
        return false;
      }
      m_miniStream = readChain(root->start, root->size, false);
      if (firstMiniFat < 0xFFFFFFFAU) {
        const auto miniFat = readChain(firstMiniFat, 0, false);
        for (std::size_t offset = 0; offset + 4 <= miniFat.size(); offset += 4) {
          m_miniFat.push_back(little<std::uint32_t>(miniFat.data() + offset));
        }
      }
      return true;
    }

    std::optional<std::vector<std::uint8_t>> stream(const char* name) const {
      for (const auto& entry : m_entries) {
        if (entry.type != 2 || g_ascii_strcasecmp(entry.name.c_str(), name) != 0) {
          continue;
        }
        if (entry.size == 0) {
          return std::vector<std::uint8_t>{};
        }
        return readChain(entry.start, entry.size, entry.size < m_miniCutoff);
      }
      return std::nullopt;
    }

  private:
    struct Entry {
      std::string name;
      std::uint8_t type = 0;
      std::uint32_t start = 0;
      std::uint64_t size = 0;
    };

    std::vector<std::uint8_t> readChain(std::uint32_t start, std::uint64_t size, bool mini) const {
      static constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEU;
      static constexpr std::uint32_t kFreeSect = 0xFFFFFFFFU;
      const auto& container = mini ? m_miniStream : *m_data;
      const auto& table = mini ? m_miniFat : m_fat;
      const std::uint64_t sectorSize = mini ? 64U : m_sectorSize;
      std::vector<std::uint8_t> result;
      if (size > 0) {
        result.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(size, 64U * 1024U * 1024U)));
      }
      std::uint32_t sector = start;
      const std::uint64_t maxSteps = container.size() / sectorSize + 2;
      std::uint64_t steps = 0;
      while (sector != kEndOfChain && sector != kFreeSect && sector < 0xFFFFFFFAU) {
        if (++steps > maxSteps) {
          break;
        }
        const std::uint64_t offset = mini ? static_cast<std::uint64_t>(sector) * sectorSize
                                          : (static_cast<std::uint64_t>(sector) + 1) * sectorSize;
        if (offset >= container.size()) {
          break;
        }
        std::uint64_t take = std::min<std::uint64_t>(sectorSize, container.size() - offset);
        if (size > 0) {
          if (result.size() >= size) {
            break;
          }
          take = std::min<std::uint64_t>(take, size - result.size());
        }
        result.insert(result.end(), container.begin() + offset, container.begin() + offset + take);
        if (size > 0 && result.size() >= size) {
          break;
        }
        if (sector >= table.size()) {
          break;
        }
        sector = table[sector];
      }
      return result;
    }

    const std::vector<std::uint8_t>* m_data = nullptr;
    unsigned m_sectorSize = 512;
    std::uint32_t m_miniCutoff = 4096;
    std::vector<std::uint32_t> m_fat, m_miniFat;
    std::vector<std::uint8_t> m_miniStream;
    std::vector<Entry> m_entries;
  };

  void appendCp1252(const std::uint8_t* bytes, std::size_t count, TextSink& sink) {
    static constexpr std::array<gunichar, 32> high{
        0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0,      0x017D, 0,      0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178,
    };
    for (std::size_t i = 0; i < count && !sink.full(); ++i) {
      const std::uint8_t byte = bytes[i];
      if (byte >= 0x80 && byte <= 0x9F) {
        if (const auto mapped = high[byte - 0x80]) {
          sink.appendUnicode(mapped);
        }
      } else {
        sink.appendUnicode(byte);
      }
    }
  }

  void appendUtf16(const std::uint8_t* bytes, std::size_t units, TextSink& sink) {
    for (std::size_t i = 0; i < units && !sink.full();) {
      const std::uint16_t unit = little<std::uint16_t>(bytes + 2 * i);
      if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < units) {
        const std::uint16_t low = little<std::uint16_t>(bytes + 2 * (i + 1));
        if (low >= 0xDC00 && low <= 0xDFFF) {
          sink.appendUnicode(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
          i += 2;
          continue;
        }
      }
      sink.appendUnicode(unit);
      ++i;
    }
  }

  bool wordPieceTable(const std::vector<std::uint8_t>& word, const std::vector<std::uint8_t>& table, TextSink& sink) {
    if (word.size() < 0x01AC || table.empty()) {
      return false;
    }
    const std::uint32_t fcClx = little<std::uint32_t>(word.data() + 0x01A2);
    const std::uint32_t lcbClx = little<std::uint32_t>(word.data() + 0x01A6);
    if (lcbClx == 0 || static_cast<std::uint64_t>(fcClx) + lcbClx > table.size()) {
      return false;
    }
    const std::size_t end = static_cast<std::size_t>(fcClx) + lcbClx;
    std::size_t pos = fcClx;
    while (pos < end) {
      const std::uint8_t kind = table[pos];
      if (kind == 1) {
        if (pos + 3 > end) {
          return false;
        }
        pos += 3 + little<std::uint16_t>(table.data() + pos + 1);
      } else if (kind == 2) {
        if (pos + 5 > end) {
          return false;
        }
        const std::uint32_t lcb = little<std::uint32_t>(table.data() + pos + 1);
        const std::size_t pcdt = pos + 5;
        if (lcb < 4 || pcdt + lcb > table.size()) {
          return false;
        }
        const std::size_t count = (lcb - 4) / 12;
        if (4 * (count + 1) + 8 * count > lcb) {
          return false;
        }
        const std::uint8_t* cps = table.data() + pcdt;
        const std::uint8_t* pcds = cps + 4 * (count + 1);
        for (std::size_t i = 0; i < count && !sink.full(); ++i) {
          const std::uint32_t cpStart = little<std::uint32_t>(cps + 4 * i);
          const std::uint32_t cpEnd = little<std::uint32_t>(cps + 4 * (i + 1));
          if (cpEnd <= cpStart) {
            continue;
          }
          const std::uint32_t characters = cpEnd - cpStart;
          if (characters > 8U * 1024U * 1024U) {
            continue;
          }
          const std::uint8_t* pcd = pcds + 8 * i;
          std::uint32_t fc = little<std::uint32_t>(pcd + 2);
          const bool compressed = (fc & 0x40000000U) != 0;
          const std::uint32_t offset = (fc & 0x3FFFFFFFU) / (compressed ? 2U : 1U);
          if (compressed) {
            if (static_cast<std::uint64_t>(offset) + characters > word.size()) {
              continue;
            }
            appendCp1252(word.data() + offset, characters, sink);
          } else {
            if (static_cast<std::uint64_t>(offset) + 2ULL * characters > word.size()) {
              continue;
            }
            appendUtf16(word.data() + offset, characters, sink);
          }
        }
        return true;
      } else {
        return false;
      }
    }
    return false;
  }

  bool extractDocText(const std::string& path, TextSink& sink, GCancellable* cancel) {
    const auto bytes = readFileLimited(path, kMaxDocumentFileBytes);
    if (!bytes || g_cancellable_is_cancelled(cancel)) {
      return false;
    }
    CompoundFile compound;
    if (!compound.open(*bytes)) {
      return false;
    }
    const auto word = compound.stream("WordDocument");
    if (!word || word->size() < 32) {
      return false;
    }
    const std::uint16_t nFib = little<std::uint16_t>(word->data() + 2);
    const std::uint16_t flags = little<std::uint16_t>(word->data() + 0x0A);
    const bool useOneTable = (flags & 0x0200U) != 0;
    auto table = compound.stream(useOneTable ? "1Table" : "0Table");
    if (!table) {
      table = compound.stream(useOneTable ? "0Table" : "1Table");
    }
    if (nFib >= 101 && table && wordPieceTable(*word, *table, sink)) {
      return true;
    }
    if (word->size() >= 0x20) {
      const std::uint32_t fcMin = little<std::uint32_t>(word->data() + 0x18);
      const std::uint32_t fcMac = little<std::uint32_t>(word->data() + 0x1C);
      if (fcMac > fcMin && fcMac <= word->size()) {
        appendCp1252(word->data() + fcMin, fcMac - fcMin, sink);
        return true;
      }
    }
    return false;
  }

  // ---- PDF first-page rendering -------------------------------------------------------------------------

  using luciole::DirectoryEntry;
  using luciole::FileIconImage;
  using luciole::GErrorPtr;
  using luciole::GioPtr;
  using luciole::GString;

  struct TemporaryDirectory {
    std::string path;
    TemporaryDirectory() {
      GError* error = nullptr;
      gchar* created = g_dir_make_tmp("luciole-pdf-XXXXXX", &error);
      const GErrorPtr owned(error);
      if (created) {
        path = created;
        g_free(created);
      }
    }
    ~TemporaryDirectory() {
      if (!path.empty()) {
        g_rmdir(path.c_str());
      }
    }
  };

  std::expected<LoadedImageFile, std::string>
  renderPdfFirstPage(const std::string& source, int pixels, GCancellable* cancel) {
    const GString program(g_find_program_in_path("pdftoppm"));
    if (!program) {
      return std::unexpected("pdftoppm unavailable");
    }
    const int side = std::clamp(pixels, 256, 2048);
    TemporaryDirectory temporary;
    if (temporary.path.empty()) {
      return std::unexpected("temporary folder unavailable");
    }
    const std::string prefix = temporary.path + "/page";
    const std::string imagePath = prefix + ".png";
    const std::string scale = std::to_string(side);
    const gchar* argv[] = {program.get(),  "-f",   "1",         "-l",          "1",
                           "-singlefile",  "-png", "-scale-to", scale.c_str(), source.c_str(),
                           prefix.c_str(), nullptr};
    GError* spawnError = nullptr;
    const GioPtr<GSubprocess> process(g_subprocess_newv(
        argv, static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        &spawnError
    ));
    {
      const GErrorPtr owned(spawnError);
      if (!process) {
        return std::unexpected("could not start pdftoppm");
      }
    }
    GError* waitError = nullptr;
    const bool waited = g_subprocess_wait(process.get(), cancel, &waitError);
    {
      const GErrorPtr owned(waitError);
    }
    if (!waited) {
      g_subprocess_force_exit(process.get());
      g_subprocess_wait(process.get(), nullptr, nullptr);
      g_unlink(imagePath.c_str());
      return std::unexpected("cancelled");
    }
    const bool exited = g_subprocess_get_if_exited(process.get());
    const int status = exited ? g_subprocess_get_exit_status(process.get()) : -1;
    if (!exited || status != 0) {
      g_unlink(imagePath.c_str());
      return std::unexpected("pdftoppm failed");
    }
    const auto bytes = readFileLimited(imagePath, kMaxPdfImageBytes);
    g_unlink(imagePath.c_str());
    if (!bytes) {
      return std::unexpected("preview image unavailable");
    }
    return luciole::decodeRasterImage(*bytes, side, luciole::kMaxImagePixels, cancel, "image/png");
  }

  bool extractPdfText(const std::string& path, TextSink& sink, GCancellable* cancel) {
    struct stat st{};
    if (::stat(path.c_str(), &st) < 0
        || !S_ISREG(st.st_mode)
        || static_cast<std::size_t>(st.st_size) > kMaxDocumentFileBytes) {
      return false;
    }
    const GString program(g_find_program_in_path("pdftotext"));
    // A path starting with '-' would be parsed as an option by pdftotext.
    if (!program || path.empty() || path.front() == '-') {
      return false;
    }
    const gchar* argv[] = {program.get(), "-layout", "-enc", "UTF-8", path.c_str(), "-", nullptr};
    GError* spawnError = nullptr;
    const GioPtr<GSubprocess> process(g_subprocess_newv(
        argv, static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        &spawnError
    ));
    {
      const GErrorPtr owned(spawnError);
      if (!process) {
        return false;
      }
    }
    GBytes* output = nullptr;
    GError* waitError = nullptr;
    const bool completed = g_subprocess_communicate(process.get(), nullptr, cancel, &output, nullptr, &waitError);
    {
      const GErrorPtr owned(waitError);
    }
    if (!completed) {
      g_subprocess_force_exit(process.get());
      g_subprocess_wait(process.get(), nullptr, nullptr);
      if (output != nullptr) {
        g_bytes_unref(output);
      }
      return false;
    }
    const bool exited = g_subprocess_get_if_exited(process.get());
    const int status = exited ? g_subprocess_get_exit_status(process.get()) : -1;
    if (!exited || status != 0) {
      if (output != nullptr) {
        g_bytes_unref(output);
      }
      return false;
    }
    if (output != nullptr) {
      gsize size = 0;
      const auto* data = static_cast<const char*>(g_bytes_get_data(output, &size));
      sink.append(std::string_view(data, std::min<std::size_t>(size, kMaxDocumentFileBytes)));
      g_bytes_unref(output);
    }
    return true;
  }
} // namespace

luciole::PreviewKind luciole::previewKind(const DirectoryEntry& entry) {
  static const std::string empty;
  const std::string& mime = entry.contentType ? *entry.contentType : empty;
  const auto ext = lowerExtension(entry.name);
  if (mime.starts_with("video/")) {
    return PreviewKind::Video;
  }
  if (mime.starts_with("audio/")) {
    return PreviewKind::Audio;
  }
  if (mime == "application/ogg") {
    return isVideoExtension(ext) ? PreviewKind::Video : PreviewKind::Audio;
  }
  if (mime == "application/pdf") {
    return PreviewKind::Pdf;
  }
  if (mime == "application/msword"
      || mime == "application/vnd.ms-word"
      || mime == "application/vnd.openxmlformats-officedocument.wordprocessingml.document"
      || mime == "application/vnd.oasis.opendocument.text"
      || mime == "application/vnd.oasis.opendocument.text-template"
      || mime == "application/epub+zip") {
    return PreviewKind::DocumentText;
  }
  if (!mime.empty() && contentTypeIsText(mime)) {
    return PreviewKind::PlainText;
  }
  // Some installed office suites register their own MIME names for the same formats (WPS reports
  // application/wps-office.docx); the extension still names the preview format.
  if (ext == "pdf") {
    return PreviewKind::Pdf;
  }
  if (ext == "doc" || ext == "docx" || ext == "odt" || ext == "epub") {
    return PreviewKind::DocumentText;
  }
  const bool generic = mime.empty() || mime == "application/octet-stream" || g_content_type_is_unknown(mime.c_str());
  if (!generic) {
    return PreviewKind::None;
  }
  if (isVideoExtension(ext)) {
    return PreviewKind::Video;
  }
  if (isAudioExtension(ext)) {
    return PreviewKind::Audio;
  }
  if (isPlainTextExtension(ext)) {
    return PreviewKind::PlainText;
  }
  return PreviewKind::None;
}

bool luciole::previewShowsText(const DirectoryEntry& entry) {
  const auto kind = previewKind(entry);
  return kind == PreviewKind::PlainText || kind == PreviewKind::DocumentText;
}

luciole::DocumentPreview luciole::extractDocumentText(const std::string& path, GCancellable* cancel) {
  DocumentPreview result;
  if (g_cancellable_is_cancelled(cancel)) {
    return result;
  }
  const auto ext = lowerExtension(path);
  const bool pdf = ext == "pdf";
  if (ext != "doc" && ext != "docx" && ext != "odt" && ext != "epub" && !pdf) {
    result.error = true;
    result.message = i18n::tr("preview.status.document-failed");
    return result;
  }
  TextSink sink;
  bool parsed = false;
  if (ext == "docx") {
    parsed = extractDocxText(path, sink, cancel);
  } else if (ext == "odt") {
    parsed = extractOdtText(path, sink, cancel);
  } else if (ext == "epub") {
    parsed = extractEpubText(path, sink, cancel);
  } else if (pdf) {
    parsed = extractPdfText(path, sink, cancel);
  } else {
    parsed = extractDocText(path, sink, cancel);
  }
  if (g_cancellable_is_cancelled(cancel)) {
    return result;
  }
  if (!parsed) {
    result.error = true;
    result.message = i18n::tr("preview.status.document-failed");
    return result;
  }
  if (sink.text.empty()) {
    result.message = i18n::tr("preview.status.no-text");
    return result;
  }
  result.shown = true;
  result.text = std::move(sink.text);
  if (sink.truncated) {
    result.message = i18n::tr("preview.status.truncated");
  }
  return result;
}

luciole::DocumentPreview luciole::renderDocumentPreview(const DirectoryEntry& entry, int pixels, GCancellable* cancel) {
  DocumentPreview result;
  if (g_cancellable_is_cancelled(cancel)) {
    return result;
  }
  const auto path = entry.location().nativePath();
  if (!path) {
    result.message = i18n::tr("preview.status.remote-file");
    return result;
  }
  const auto kind = previewKind(entry);
  if (kind == PreviewKind::Pdf) {
    struct stat before{};
    if (::lstat(path->c_str(), &before) < 0 || !S_ISREG(before.st_mode)) {
      result.error = true;
      result.message = i18n::tr("preview.status.read-error");
      return result;
    }
    if (!matchesEntry(entry, before)) {
      result.message = i18n::tr("preview.status.file-changed");
      return result;
    }
    auto rendered = renderPdfFirstPage(*path, pixels, cancel);
    if (g_cancellable_is_cancelled(cancel)) {
      return result;
    }
    if (!rendered) {
      result.error = true;
      result.message = i18n::tr("preview.status.pdf-failed");
      return result;
    }
    struct stat after{};
    if (::lstat(path->c_str(), &after) < 0 || statStamp(after) != statStamp(before)) {
      result.message = i18n::tr("preview.status.file-changed");
      return result;
    }
    auto image = std::make_shared<FileIconImage>();
    image->pixels = std::make_shared<const LoadedImageFile>(std::move(*rendered));
    image->path = *path;
    image->ready = true;
    image->sourceKey = "document-preview:" + *path;
    image->revision = std::format(
        "{}:{}:{}", entry.modifiedSeconds.value_or(0), entry.size.value_or(0), std::clamp(pixels, 256, 2048)
    );
    result.image = std::move(image);
    result.shown = true;
    return result;
  }
  if (kind != PreviewKind::DocumentText) {
    return result;
  }

  struct stat before{};
  switch (checkNativeFile(entry, *path, nullptr)) {
  case FileCheck::Failed:
    result.error = true;
    result.message = i18n::tr("preview.status.read-error");
    return result;
  case FileCheck::Changed:
    result.message = i18n::tr("preview.status.file-changed");
    return result;
  case FileCheck::Ok:
    break;
  }
  if (::lstat(path->c_str(), &before) < 0) {
    result.error = true;
    result.message = i18n::tr("preview.status.read-error");
    return result;
  }
  const auto ext = lowerExtension(entry.name);
  TextSink sink;
  bool parsed = false;
  if (ext == "docx"
      || (entry.contentType
          && *entry.contentType == "application/vnd.openxmlformats-officedocument.wordprocessingml.document")) {
    parsed = extractDocxText(*path, sink, cancel);
  } else if (
      ext == "odt"
      || (entry.contentType
          && (*entry.contentType == "application/vnd.oasis.opendocument.text"
              || *entry.contentType == "application/vnd.oasis.opendocument.text-template"))
  ) {
    parsed = extractOdtText(*path, sink, cancel);
  } else if (ext == "epub" || (entry.contentType && *entry.contentType == "application/epub+zip")) {
    parsed = extractEpubText(*path, sink, cancel);
  } else {
    parsed = extractDocText(*path, sink, cancel);
  }
  if (g_cancellable_is_cancelled(cancel)) {
    return result;
  }
  if (!parsed) {
    result.error = true;
    result.message = i18n::tr("preview.status.document-failed");
    return result;
  }
  if (checkNativeFile(entry, *path, &before) == FileCheck::Changed) {
    result.message = i18n::tr("preview.status.file-changed");
    return result;
  }
  if (sink.text.empty()) {
    result.message = i18n::tr("preview.status.no-text");
    return result;
  }
  result.shown = true;
  result.text = std::move(sink.text);
  if (sink.truncated) {
    result.message = i18n::tr("preview.status.truncated");
  }
  return result;
}
