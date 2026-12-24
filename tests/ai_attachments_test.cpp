#include "ai/ai_attachments.h"
#include "test_check.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <print>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace {
  using luciole::ai::AiAttachmentKind;

  struct TempDir {
    std::filesystem::path path;

    TempDir() {
      gchar* dir = g_dir_make_tmp("luciole-attachments-XXXXXX", nullptr);
      if (dir != nullptr) {
        path = std::filesystem::path(dir);
      }
      g_free(dir);
    }
    ~TempDir() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
  };

  std::string writeFile(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return path.string();
  }

  // Builds a single-page PDF with one text line and correct xref offsets, so pdftotext can parse it.
  std::string makeMinimalPdf(std::string_view text) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<std::size_t> offsets;
    const auto addObject = [&](const std::string& body) {
      offsets.push_back(pdf.size());
      pdf += body;
      pdf += '\n';
    };
    addObject("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj");
    addObject("2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj");
    addObject(
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R "
        "/Resources << /Font << /F1 5 0 R >> >> >>\nendobj"
    );
    const std::string stream = "BT /F1 24 Tf 40 100 Td (" + std::string(text) + ") Tj ET";
    addObject(
        "4 0 obj\n<< /Length " + std::to_string(stream.size()) + " >>\nstream\n" + stream + "\nendstream\nendobj"
    );
    addObject("5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj");
    const std::size_t xref = pdf.size();
    pdf += "xref\n0 6\n0000000000 65535 f \n";
    for (const std::size_t offset : offsets) {
      char buffer[32];
      std::snprintf(buffer, sizeof(buffer), "%010zu 00000 n \n", offset);
      pdf += buffer;
    }
    pdf += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n";
    pdf += std::to_string(xref);
    pdf += "\n%%EOF\n";
    return pdf;
  }

  void testTextFile() {
    TempDir dir;
    const auto file = writeFile(dir.path / "notes.txt", "hello attachment");
    const auto attachment = luciole::ai::loadAttachmentFromFile(file);
    TEST_CHECK(attachment.has_value());
    TEST_CHECK(attachment->kind == AiAttachmentKind::Text);
    TEST_CHECK(attachment->name == "notes.txt");
    TEST_CHECK(attachment->mimeType == "text/plain");
    TEST_CHECK(attachment->data == "hello attachment");
  }

  void testImageFile() {
    TempDir dir;
    const std::string bytes("\x89PNG\r\n\x1a\n", 8);
    const auto file = writeFile(dir.path / "shot.png", bytes);
    const auto attachment = luciole::ai::loadAttachmentFromFile(file);
    TEST_CHECK(attachment.has_value());
    TEST_CHECK(attachment->kind == AiAttachmentKind::Image);
    TEST_CHECK(attachment->name == "shot.png");
    TEST_CHECK(attachment->mimeType == "image/png");
    gsize decodedLength = 0;
    guchar* decoded = g_base64_decode(attachment->data.c_str(), &decodedLength);
    TEST_CHECK(decoded != nullptr);
    TEST_CHECK(decodedLength == bytes.size());
    TEST_CHECK(std::string(reinterpret_cast<const char*>(decoded), decodedLength) == bytes);
    g_free(decoded);
  }

  void testClipboardImage() {
    const auto jpeg = luciole::ai::makeImageAttachment("clip.jpg", "jpg", "jpeg-bytes");
    TEST_CHECK(jpeg.has_value());
    TEST_CHECK(jpeg->kind == AiAttachmentKind::Image);
    TEST_CHECK(jpeg->name == "clip.jpg");
    TEST_CHECK(jpeg->mimeType == "image/jpeg");
    const auto webp = luciole::ai::makeImageAttachment("clip.webp", ".webp", "webp-bytes");
    TEST_CHECK(webp.has_value());
    TEST_CHECK(webp->mimeType == "image/webp");

    const auto unsupported = luciole::ai::makeImageAttachment("clip.bmp", "bmp", "bmp-bytes");
    TEST_CHECK(!unsupported.has_value());
    TEST_CHECK(!unsupported.error().empty());
    const auto oversized =
        luciole::ai::makeImageAttachment("big.png", "png", std::string(luciole::ai::kMaxAttachmentImageBytes + 1, 'x'));
    TEST_CHECK(!oversized.has_value());
    TEST_CHECK(!oversized.error().empty());
  }

  void testRejections() {
    TempDir dir;
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile((dir.path / "missing.txt").string()).has_value());
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(dir.path.string()).has_value());
    // NUL bytes mark a binary file even when the name ends in .txt.
    const auto binary = writeFile(dir.path / "blob.txt", std::string_view("abc\0def", 7));
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(binary).has_value());
    const auto invalidUtf8 = writeFile(dir.path / "bad.txt", std::string_view("ok\xff\xfe", 4));
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(invalidUtf8).has_value());
    const auto bigText = writeFile(dir.path / "big.txt", std::string(luciole::ai::kMaxAttachmentTextBytes + 1, 'a'));
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(bigText).has_value());
    // Unsupported image extension stays unsupported even when the file exists.
    const auto bmp = writeFile(dir.path / "clip.bmp", "BM");
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(bmp).has_value());
  }

  void testBoundariesAndSanitizedNames() {
    TempDir dir;
    // Empty text files and files at exactly the text limit are accepted.
    const auto empty = writeFile(dir.path / "empty.txt", "");
    const auto emptyAttachment = luciole::ai::loadAttachmentFromFile(empty);
    TEST_CHECK(emptyAttachment.has_value());
    TEST_CHECK(emptyAttachment->kind == AiAttachmentKind::Text);
    TEST_CHECK(emptyAttachment->data.empty());

    const auto exactText = writeFile(dir.path / "exact.txt", std::string(luciole::ai::kMaxAttachmentTextBytes, 'a'));
    TEST_CHECK(luciole::ai::loadAttachmentFromFile(exactText).has_value());

    // Upper-case and multi-dot names resolve the same as lower-case extensions.
    const std::string png("\x89PNG\r\n\x1a\n", 8);
    const auto upperPng = writeFile(dir.path / "SHOT.PNG", png);
    const auto upperPngAttachment = luciole::ai::loadAttachmentFromFile(upperPng);
    TEST_CHECK(upperPngAttachment.has_value());
    TEST_CHECK(upperPngAttachment->kind == AiAttachmentKind::Image);
    TEST_CHECK(upperPngAttachment->mimeType == "image/png");
    const auto upperJpg = writeFile(dir.path / "PHOTO.JPG", "jpeg");
    const auto jpgAttachment = luciole::ai::loadAttachmentFromFile(upperJpg);
    TEST_CHECK(jpgAttachment.has_value() && jpgAttachment->mimeType == "image/jpeg");
    const auto multiDot = writeFile(dir.path / "archive.tar.gz", "text-data");
    const auto multiDotAttachment = luciole::ai::loadAttachmentFromFile(multiDot);
    TEST_CHECK(multiDotAttachment.has_value() && multiDotAttachment->kind == AiAttachmentKind::Text);
    const auto noExtension = writeFile(dir.path / "README", "readme");
    TEST_CHECK(luciole::ai::loadAttachmentFromFile(noExtension).has_value());

    // Exact image limits pass for both raw bytes and files; one byte more is rejected.
    const std::string exactImage(luciole::ai::kMaxAttachmentImageBytes, 'x');
    const auto exactMade = luciole::ai::makeImageAttachment("exact.png", "png", exactImage);
    TEST_CHECK(exactMade.has_value());
    TEST_CHECK(exactMade->kind == AiAttachmentKind::Image);
    TEST_CHECK(exactMade->data.size() > luciole::ai::kMaxAttachmentImageBytes);

    const auto emptyImage = luciole::ai::makeImageAttachment("zero.png", ".PNG", "");
    TEST_CHECK(emptyImage.has_value());
    TEST_CHECK(emptyImage->data.empty());
    TEST_CHECK(!luciole::ai::makeImageAttachment("x.tiff", "tiff", "x").has_value());
    TEST_CHECK(
        !luciole::ai::makeImageAttachment("x.png", "png", std::string(luciole::ai::kMaxAttachmentImageBytes + 1, 'x'))
             .has_value()
    );

    const auto exactImageFile = writeFile(dir.path / "exact.png", exactImage);
    const auto exactImageAttachment = luciole::ai::loadAttachmentFromFile(exactImageFile);
    TEST_CHECK(exactImageAttachment.has_value());
    TEST_CHECK(exactImageAttachment->kind == AiAttachmentKind::Image);
    const auto hugeImageFile =
        writeFile(dir.path / "huge.png", std::string(luciole::ai::kMaxAttachmentImageBytes + 1, 'x'));
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(hugeImageFile).has_value());

    // Non-regular files are rejected without opening them.
    const auto fifoPath = dir.path / "pipe.txt";
    TEST_CHECK(::mkfifo(fifoPath.c_str(), 0600) == 0);
    TEST_CHECK(!luciole::ai::loadAttachmentFromFile(fifoPath.string()).has_value());

    // Arbitrary filename bytes are sanitized to valid UTF-8 on the attachment.
    const auto weirdPath = dir.path / std::string("bad\xffname.txt");
    writeFile(weirdPath, "hello");
    const auto weird = luciole::ai::loadAttachmentFromFile(weirdPath.string());
    TEST_CHECK(weird.has_value());
    TEST_CHECK(weird->kind == AiAttachmentKind::Text);
    TEST_CHECK(g_utf8_validate(weird->name.data(), static_cast<gssize>(weird->name.size()), nullptr));
    TEST_CHECK(weird->name.contains("bad"));
    TEST_CHECK(weird->name.ends_with(".txt"));
  }
  void testPdfAttachment() {
    gchar* program = g_find_program_in_path("pdftotext");
    const bool available = program != nullptr;
    g_free(program);
    if (!available) {
      return;
    }
    TempDir dir;
    const auto file = writeFile(dir.path / "report.pdf", makeMinimalPdf("Hello PDF attachment"));
    const auto attachment = luciole::ai::loadAttachmentFromFile(file);
    TEST_CHECK(attachment.has_value());
    TEST_CHECK(attachment->kind == AiAttachmentKind::Text);
    TEST_CHECK(attachment->name == "report.pdf");
    TEST_CHECK(attachment->mimeType == "text/plain");
    TEST_CHECK(attachment->data.contains("Hello PDF attachment"));

    // A broken PDF fails text extraction instead of being attached as raw binary data.
    const auto broken = writeFile(dir.path / "broken.pdf", "%PDF-1.4\nnot a valid pdf\n");
    const auto brokenAttachment = luciole::ai::loadAttachmentFromFile(broken);
    TEST_CHECK(!brokenAttachment.has_value());
    TEST_CHECK(!brokenAttachment.error().empty());
  }
} // namespace

int main() {
  try {
    testTextFile();
    testImageFile();
    testClipboardImage();
    testRejections();
    testBoundariesAndSanitizedNames();
    testPdfAttachment();
    std::println("ai attachments tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai attachments test: {}", error.what());
    return 1;
  }
}
