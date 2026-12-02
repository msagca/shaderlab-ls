#include <lsp/transport.hpp>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <algorithm>
#include <common/util.hpp>
#include <cstdio>
#include <cstdlib>
namespace sls {
Transport::Transport() {
#ifdef _WIN32
  // Elsewhere the streams are binary already.
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}
std::optional<std::string> Transport::read() {
  size_t contentLength = 0;
  bool haveLength = false;
  std::string line;
  while (true) {
    line.clear();
    int c;
    while ((c = std::fgetc(stdin)) != EOF && c != '\n')
      line.push_back(static_cast<char>(c));
    if (c == EOF)
      return std::nullopt;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty()) {
      if (haveLength)
        break;
      continue; // Tolerate stray blank lines between messages.
    }
    if (istartsWith(line, "Content-Length:")) {
      contentLength = std::strtoull(line.c_str() + 15, nullptr, 10);
      haveLength = true;
    }
  }
  // A length no message comes near is a corrupt header, not a reason to allocate it: the body is read past in pieces
  // and answered as unparsable, rather than taking the server down with bad_alloc.
  constexpr size_t kMaxMessage = size_t(256) << 20;
  if (contentLength > kMaxMessage) {
    char skip[1 << 16];
    for (size_t left = contentLength; left > 0;) {
      size_t got = std::fread(skip, 1, std::min(left, sizeof skip), stdin);
      if (got == 0)
        return std::nullopt;
      left -= got;
    }
    return std::string();
  }
  std::string body(contentLength, '\0');
  size_t read = contentLength == 0 ? 0 : std::fread(body.data(), 1, contentLength, stdin);
  if (read != contentLength)
    return std::nullopt;
  return body;
}
void Transport::write(const nlohmann::json &message) {
  std::string body = message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  std::lock_guard lock(writeMutex_);
  std::fprintf(stdout, "Content-Length: %zu\r\n\r\n", body.size());
  std::fwrite(body.data(), 1, body.size(), stdout);
  std::fflush(stdout);
}
} // namespace sls
