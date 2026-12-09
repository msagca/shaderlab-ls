#include <analysis/variant.hpp>
#include <common/util.hpp>
#include <compiler/dxc.hpp>
#include <compiler/fxc.hpp>
#include <cstdio>
#include <format/diff.hpp>
#include <format/formatter.hpp>
#include <lsp/semantic_tokens.hpp>
#include <lsp/server.hpp>
#include <shaderlab/parser.hpp>
#include <unity/project.hpp>
using json = nlohmann::json;
namespace sls {
namespace {
  constexpr int kParseError = -32700;
  constexpr int kInvalidRequest = -32600;
  constexpr int kMethodNotFound = -32601;
  constexpr int kServerNotInitialized = -32002;
  constexpr int kRequestFailed = -32803;
  constexpr int kContentModified = -32801;
  constexpr int kRequestCancelled = -32800;
  // Arguments: the document's URI, then a keyword set and the keyword of it to enable ("_" for none); the URI alone
  // goes back to the default variant.
  constexpr const char *kCheckVariant = "shaderlab-ls.checkVariant";
  json diagnosticJson(const Analysis &analysis, const Diagnostic &diagnostic, Encoding encoding) {
    Span span = diagnostic.span;
    span.begin = std::min(span.begin, analysis.text.size());
    span.end = std::min(std::max(span.end, span.begin), analysis.text.size());
    json result{{"range", toRange(analysis.text, analysis.lines, span, encoding)},
      {"severity", static_cast<int>(diagnostic.severity)},
      {"source", diagnostic.source},
      {"message", diagnostic.message}};
    if (!diagnostic.code.empty())
      result["code"] = diagnostic.code;
    if (diagnostic.unnecessary)
      result["tags"] = json::array({1}); // DiagnosticTag.Unnecessary
    if (diagnostic.related) {
      const RelatedLocation &related = *diagnostic.related;
      json position{{"line", std::max(related.line, 0)}, {"character", std::max(related.column, 0)}};
      result["relatedInformation"] = json::array(
        {{{"location", {{"uri", pathToUri(std::filesystem::path(std::u8string(related.path.begin(), related.path.end())))}, {"range", {{"start", position}, {"end", position}}}}},
          {"message", related.message}}});
    }
    return result;
  }
  // Moves diagnostics on `before` to where their text is in `after`. The edit is what lies between the two texts'
  // common start and common end: a diagnostic after it moves by the change in length, and one that touches it is
  // dropped, its code having changed, until the next compile reports on it again.
  void followEdit(std::vector<Diagnostic> &diagnostics, std::string_view before, std::string_view after) {
    if (diagnostics.empty() || before == after)
      return;
    size_t prefix = 0;
    size_t shorter = std::min(before.size(), after.size());
    while (prefix < shorter && before[prefix] == after[prefix])
      ++prefix;
    size_t suffix = 0;
    while (suffix < shorter - prefix && before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix])
      ++suffix;
    size_t editEnd = before.size() - suffix; // in `before`
    // An edit right beside a span changes what it covers when it continues the span's identifier: `a` becoming `ab`.
    auto ident = [](std::string_view text, size_t at) { return at < text.size() && isIdentChar(text[at]); };
    bool joinsBefore = ident(before, prefix) || ident(after, prefix);
    bool joinsAfter = (editEnd > 0 && ident(before, editEnd - 1)) || (after.size() - suffix > 0 && ident(after, after.size() - suffix - 1));
    std::erase_if(diagnostics, [&](Diagnostic &diagnostic) {
      Span &span = diagnostic.span;
      if (span.end < prefix || (span.end == prefix && !joinsBefore))
        return false;
      if (span.begin > editEnd || (span.begin == editEnd && !joinsAfter)) {
        span.begin = span.begin - before.size() + after.size();
        span.end = span.end - before.size() + after.size();
        return false;
      }
      return true;
    });
  }
  // Which HLSL compilers there are before any project is known. A project's Unity editor may still bring a DXC.
  json compilerLog(const CheckOptions &options) {
    const Fxc &fxc = Fxc::instance();
    const Dxc *dxc = nullptr;
    if (!options.dxcLibrary.empty() && Dxc::load(options.dxcLibrary).available()) {
      dxc = &Dxc::load(options.dxcLibrary);
    } else if (Dxc::load({}).available()) {
      dxc = &Dxc::load({});
    }
    std::string found;
    if (fxc.available())
      found = "FXC (" + fxc.libraryPath() + ")";
    if (dxc)
      found += (found.empty() ? "" : ", ") + std::string("DXC (") + dxc->libraryPath() + ")";
    if (!found.empty())
      return {{"type", 3}, {"message", "HLSL compilers: " + found}};
    return {{"type", 2},
      {"message", "No HLSL compiler found: FXC exists on Windows only, and there is no " + std::string(dxcLibraryName()) + " on the library path or at dxcPath. HLSL is compiled only in projects whose Unity editor "
                                                                                                                           "ships DXC."}};
  }
} // namespace
Server::Server(Transport &transport)
  : transport_(transport) {
  worker_ = std::thread([this] { workerLoop(); });
  requestThread_ = std::thread([this] { requestLoop(); });
  index_.onLog([this](const std::string &message) { notify("window/logMessage", {{"type", 4}, {"message", message}}); });
  index_.onIdle([this] { includersChanged(); });
}
Server::~Server() {
  {
    std::lock_guard lock(workerMutex_);
    stopping_ = true;
  }
  workerWake_.notify_all();
  if (worker_.joinable())
    worker_.join();
  {
    std::lock_guard lock(requestsMutex_);
    requestsStopping_ = true;
  }
  requestsWake_.notify_all();
  if (requestThread_.joinable())
    requestThread_.join();
}
void Server::defer(const json &id, std::function<json()> work, std::string uri, int version) {
  std::string key = id.dump();
  auto job = [this, id, key, work = std::move(work), uri = std::move(uri), version] {
    bool cancelled;
    {
      std::lock_guard lock(requestsMutex_);
      cancelled = cancelled_.erase(key) > 0;
      queued_.erase(key);
    }
    if (cancelled) {
      respondError(id, kRequestCancelled, "The request was cancelled.");
      return;
    }
    if (!uri.empty() && documentVersion(uri) != version) {
      respondError(id, kContentModified, "The document changed before the request could be answered.");
      return;
    }
    try {
      respond(id, work());
    } catch (const RequestRefused &e) {
      respondError(id, kRequestFailed, e.what());
    } catch (const std::exception &e) {
      respondError(id, kRequestFailed, e.what());
      std::fprintf(stderr, "shaderlab-ls: %s\n", e.what());
    }
  };
  {
    std::lock_guard lock(requestsMutex_);
    queued_.insert(key);
    requests_.push_back(std::move(job));
  }
  requestsWake_.notify_one();
}
void Server::requestLoop() {
  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock lock(requestsMutex_);
      requestsWake_.wait(lock, [this] { return requestsStopping_ || !requests_.empty(); });
      if (requestsStopping_)
        return;
      job = std::move(requests_.front());
      requests_.pop_front();
    }
    job();
  }
}
std::optional<int> Server::documentVersion(const std::string &uri) {
  std::lock_guard lock(documentsMutex_);
  auto it = documents_.find(uri);
  if (it == documents_.end())
    return std::nullopt;
  return it->second.version;
}
int Server::run() {
  while (!exit_) {
    auto body = transport_.read();
    if (!body)
      break;
    json message;
    try {
      message = json::parse(*body);
    } catch (const std::exception &e) {
      transport_.write({{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", kParseError}, {"message", e.what()}}}});
      continue;
    }
    try {
      dispatch(message);
    } catch (const RequestRefused &e) {
      if (message.contains("id"))
        respondError(message["id"], kRequestFailed, e.what());
    } catch (const std::exception &e) {
      if (message.contains("id"))
        respondError(message["id"], kRequestFailed, e.what());
      std::fprintf(stderr, "shaderlab-ls: %s\n", e.what());
    }
  }
  return shutdownRequested_ ? 0 : 1;
}
void Server::respond(const json &id, json result) {
  transport_.write({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
}
void Server::respondError(const json &id, int code, const std::string &message) {
  transport_.write({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}});
}
void Server::request(const std::string &method, json params) {
  transport_.write({{"jsonrpc", "2.0"}, {"id", "shaderlab-ls-" + std::to_string(nextRequest_++)}, {"method", method}, {"params", std::move(params)}});
}
void Server::notify(const std::string &method, json params) {
  transport_.write({{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}
std::shared_ptr<const Analysis> Server::snapshot(const std::string &uri) {
  std::lock_guard lock(documentsMutex_);
  auto it = documents_.find(uri);
  return it == documents_.end() ? nullptr : it->second.analysis;
}
void Server::dispatch(const json &message) {
  if (!message.is_object() || !message.contains("method"))
    return; // responses to our requests are ignored
  const std::string method = message["method"].get<std::string>();
  const bool isRequest = message.contains("id");
  const json id = isRequest ? message["id"] : json();
  const json params = message.value("params", json::object());
  if (method == "initialize") {
    respond(id, initialize(params));
    initialized_ = true;
    return;
  }
  if (method == "initialized") {
    if (watching_)
      watchFiles();
    return;
  }
  if (method == "exit") {
    exit_ = true;
    return;
  }
  // Only a request still waiting for the request thread can be dropped; the others are answered as they are.
  if (method == "$/cancelRequest") {
    std::string key = params.value("id", json()).dump();
    std::lock_guard lock(requestsMutex_);
    if (queued_.contains(key))
      cancelled_.insert(key);
    return;
  }
  if (!initialized_) {
    if (isRequest)
      respondError(id, kServerNotInitialized, "Server not initialized");
    return;
  }
  if (method == "shutdown") {
    shutdownRequested_ = true;
    respond(id, nullptr);
    return;
  }
  if (shutdownRequested_ && isRequest) {
    respondError(id, kInvalidRequest, "Server is shutting down");
    return;
  }
  if (method == "textDocument/didOpen") {
    const json &doc = params.at("textDocument");
    openOrChange(doc.at("uri").get<std::string>(), doc.value("version", 0), doc.at("text").get<std::string>());
    return;
  }
  if (method == "textDocument/didChange") {
    const json &doc = params.at("textDocument");
    const json &changes = params.at("contentChanges");
    if (changes.empty())
      return;
    // Full synchronization: the last change carries the whole text.
    openOrChange(doc.at("uri").get<std::string>(), doc.value("version", 0), changes.back().at("text").get<std::string>());
    return;
  }
  if (method == "textDocument/didSave") {
    schedule(params.at("textDocument").at("uri").get<std::string>(), std::chrono::milliseconds(0));
    return;
  }
  if (method == "textDocument/didClose") {
    std::string uri = params.at("textDocument").at("uri").get<std::string>();
    {
      std::lock_guard lock(documentsMutex_);
      documents_.erase(uri);
    }
    index_.documentClosed(uriToPath(uri));
    {
      std::lock_guard lock(outerMutex_);
      outerCache_.erase(pathKey(uriToPath(uri)));
    }
    notify("textDocument/publishDiagnostics", {{"uri", uri}, {"diagnostics", json::array()}});
    return;
  }
  if (method == "workspace/didChangeWatchedFiles") {
    constexpr int kDeleted = 3; // FileChangeType
    for (const json &change : params.value("changes", json::array())) {
      std::filesystem::path path = uriToPath(change.value("uri", ""));
      if (change.value("type", 0) == kDeleted)
        index_.fileDeleted(path);
      else
        index_.fileChanged(path);
    }
    return;
  }
  if (method == "workspace/didChangeConfiguration") {
    json settings = params.value("settings", json::object());
    if (settings.contains("shaderlab"))
      settings = settings["shaderlab"];
    if (settings.is_object())
      applySettings(settings);
    std::vector<std::string> uris;
    {
      std::lock_guard lock(documentsMutex_);
      for (const auto &[uri, doc] : documents_)
        uris.push_back(uri);
    }
    // The keywords, defines and platform decide what the #if directives leave out, as well as what is compiled.
    for (const std::string &uri : uris)
      reanalyze(uri);
    {
      std::lock_guard lock(settingsMutex_);
      index_.setRoots(roots_, context_.editorOverride); // the editor decides where package includes resolve
    }
    return;
  }
  if (method == "workspace/symbol") {
    FeatureContext context;
    {
      std::lock_guard lock(settingsMutex_);
      context = context_;
    }
    defer(id, [this, query = params.value("query", ""), context] { return workspaceSymbols(query, workspaceFor(true), context); });
    return;
  }
  if (method == "workspace/executeCommand") {
    executeCommand(params);
    respond(id, nullptr);
    return;
  }
  if (method == "workspace/didChangeWorkspaceFolders") {
    const json event = params.value("event", json::object());
    std::lock_guard lock(settingsMutex_);
    for (const json &folder : event.value("removed", json::array())) {
      std::string key = pathKey(uriToPath(folder.value("uri", "")));
      std::erase_if(roots_, [&](const std::filesystem::path &root) { return pathKey(root) == key; });
    }
    for (const json &folder : event.value("added", json::array()))
      roots_.push_back(uriToPath(folder.value("uri", "")));
    index_.setRoots(roots_, context_.editorOverride);
    return;
  }
  if (method == "textDocument/formatting" || method == "textDocument/rangeFormatting") {
    std::string uri = params.at("textDocument").at("uri").get<std::string>();
    auto analysis = snapshot(uri);
    auto version = documentVersion(uri);
    if (!analysis || !version) {
      respond(id, nullptr);
      return;
    }
    std::optional<std::pair<size_t, size_t>> lines;
    if (method == "textDocument/rangeFormatting") {
      const json &range = params.at("range");
      size_t first = range.at("start").at("line").get<size_t>();
      size_t last = range.at("end").at("line").get<size_t>();
      // A selection that ends at the start of a line does not take that line in.
      if (last > first && range.at("end").at("character").get<int>() == 0)
        --last;
      lines = {first, last};
    }
    // clang-format may take a while, or hang until it is killed.
    defer(id, [this, analysis, lines] { return formatEdits(*analysis, lines); }, uri, *version);
    return;
  }
  if (method == "textDocument/completion" || method == "textDocument/hover" || method == "textDocument/definition" ||
      method == "textDocument/documentSymbol" || method == "textDocument/references" ||
      method == "textDocument/documentHighlight" || method == "textDocument/prepareRename" ||
      method == "textDocument/rename" || method == "textDocument/semanticTokens/full" || method == "textDocument/codeAction" ||
      method == "textDocument/signatureHelp") {
    std::string uri = params.at("textDocument").at("uri").get<std::string>();
    auto analysis = snapshot(uri);
    auto version = documentVersion(uri);
    if (!analysis || !version) {
      respond(id, nullptr);
      return;
    }
    FeatureContext context;
    {
      std::lock_guard lock(settingsMutex_);
      context = context_;
    }
    context.outer = outerContext(analysis);
    if (method == "textDocument/documentSymbol") {
      respond(id, documentSymbols(*analysis, context));
      return;
    }
    if (method == "textDocument/codeAction") {
      respond(id, codeActions(*analysis, uri, params));
      return;
    }
    if (method == "textDocument/semanticTokens/full") {
      bool wanted;
      {
        std::lock_guard lock(settingsMutex_);
        wanted = analysis->kind == DocumentKind::ShaderLab ? semanticTokens_.shaderLab
                 : analysis->kind == DocumentKind::Glsl    ? semanticTokens_.glsl
                                                           : semanticTokens_.hlsl;
      }
      respond(id, wanted ? semanticTokens(*analysis, context) : json{{"data", json::array()}});
      return;
    }
    const json &position = params.at("position");
    size_t offset = analysis->lines.toOffset(
      analysis->text,
      {position.at("line").get<int>(), position.at("character").get<int>()},
      context.encoding);
    if (method == "textDocument/completion")
      respond(id, completion(*analysis, offset, context));
    if (method == "textDocument/hover")
      respond(id, hover(*analysis, offset, context));
    if (method == "textDocument/signatureHelp")
      respond(id, signatureHelp(*analysis, offset, context));
    if (method == "textDocument/definition")
      respond(id, definition(*analysis, offset, context));
    if (method == "textDocument/documentHighlight")
      respond(id, documentHighlights(*analysis, offset, context));
    // These look through the workspace, which waits for the index's first crawl.
    if (method == "textDocument/references") {
      bool includeDeclaration = params.value("context", json::object()).value("includeDeclaration", true);
      defer(id, [=, this] { return references(*analysis, uri, offset, includeDeclaration, context, workspaceFor(true)); }, uri, *version);
    }
    if (method == "textDocument/prepareRename")
      defer(id, [=, this] { return prepareRename(*analysis, offset, context, workspaceFor(true)); }, uri, *version);
    if (method == "textDocument/rename") {
      std::string newName = params.at("newName").get<std::string>();
      defer(id, [=, this] { return rename(*analysis, uri, offset, newName, context, workspaceFor(true)); }, uri, *version);
    }
    return;
  }
  if (isRequest)
    respondError(id, kMethodNotFound, "Method not found: " + method);
}
Workspace Server::workspaceFor(bool wait) {
  std::vector<std::filesystem::path> roots;
  std::filesystem::path editorOverride;
  {
    std::lock_guard lock(settingsMutex_);
    roots = roots_;
    editorOverride = context_.editorOverride;
  }
  std::map<std::string, Workspace::OpenDocument> open;
  {
    std::lock_guard lock(documentsMutex_);
    for (const auto &[uri, document] : documents_)
      open[pathKey(document.analysis->path)] = {uri, document.analysis};
  }
  // A document open from outside every workspace folder, or with no folder at all, still reaches the rest of its
  // Unity project.
  for (const auto &[key, document] : open) {
    if (Workspace(roots, {}).contains(document.analysis->path))
      continue;
    auto project = UnityProject::forFile(document.analysis->path, editorOverride);
    if (!project->root().empty())
      roots.push_back(project->root());
  }
  // A client that reports no file changes has the folders crawled again, at most every few seconds, for changes made
  // outside the editor. The index answers meanwhile with what it has.
  if (!watching_)
    index_.refresh();
  // The first crawl of a large project takes a while; until it is done, the folders are read as they are.
  bool ready = index_.waitReady(wait ? std::chrono::seconds(10) : std::chrono::seconds(0));
  return Workspace(roots, std::move(open), ready ? &index_ : nullptr);
}
std::vector<std::shared_ptr<const CachedFile>> Server::outerContext(const std::shared_ptr<const Analysis> &document) {
  const Analysis &analysis = *document;
  if (analysis.kind != DocumentKind::HlslInclude)
    return {};
  std::string key = pathKey(analysis.path);
  std::filesystem::path editorOverride;
  {
    std::lock_guard lock(settingsMutex_);
    editorOverride = context_.editorOverride;
  }
  // The includers as they are now; the context is worked out again only when one of them changed, not whenever this
  // file does.
  Workspace workspace = workspaceFor(false);
  // The includers, nearest first, whose declarations an include file is taken to see, and how many files they bring.
  constexpr size_t kContextIncluders = 16, kFiles = 400;
  std::vector<std::shared_ptr<const Analysis>> includers;
  for (const std::filesystem::path &path : index_.includers(analysis.path, kContextIncluders)) {
    if (auto includer = workspace.analysis(path))
      includers.push_back(std::move(includer));
  }
  {
    std::lock_guard lock(outerMutex_);
    auto it = outerCache_.find(key);
    if (it != outerCache_.end() && it->second.includers == includers)
      return it->second.files;
  }
  std::vector<std::shared_ptr<const CachedFile>> files;
  std::set<std::string> seen{key};
  // The nearest includers first, each with what it includes besides this file: what this file's code is compiled
  // with, wherever it is included.
  for (const std::shared_ptr<const Analysis> &includer : includers) {
    if (!seen.insert(pathKey(includer->path)).second)
      continue;
    auto file = std::make_shared<CachedFile>();
    file->path = includer->path;
    file->text = includer->text;
    file->lines = includer->lines;
    std::vector<size_t> code;
    for (size_t u = 0; u < includer->units.size(); ++u) {
      if (includer->isGlsl(u))
        continue;
      code.push_back(u);
      const HlslScan &scan = includer->units[u].scan;
      file->scan.decls.insert(file->scan.decls.end(), scan.decls.begin(), scan.decls.end());
      file->scan.includes.insert(file->scan.includes.end(), scan.includes.begin(), scan.includes.end());
    }
    files.push_back(std::move(file));
    for (auto &included : includedFiles(*includer, code, editorOverride)) {
      if (seen.insert(pathKey(included->path)).second)
        files.push_back(std::move(included));
    }
    if (files.size() >= kFiles)
      break;
  }
  std::lock_guard lock(outerMutex_);
  outerCache_[key] = {std::move(includers), files};
  return files;
}
void Server::watchFiles() {
  json watcher{{"globPattern", "**/*.{shader,hlsl,cginc,hlslinc,compute}"}};
  json registration{{"id", "shaderlab-ls-files"}, {"method", "workspace/didChangeWatchedFiles"}, {"registerOptions", {{"watchers", json::array({watcher})}}}};
  request("client/registerCapability", {{"registrations", json::array({registration})}});
}
std::vector<std::shared_ptr<const Analysis>> Server::includerAnalyses(const std::filesystem::path &path) {
  if (documentKindFor(path) != DocumentKind::HlslInclude)
    return {};
  std::vector<std::filesystem::path> direct = index_.directIncluders(path);
  if (direct.empty())
    return {};
  // Code is faded only when no includer compiles it, which checking some of them cannot tell. A file with more
  // includers than are worth analyzing gets none, and its #if directives are worked out on their own.
  constexpr size_t kFadingIncluders = 8;
  if (direct.size() > kFadingIncluders)
    return {};
  Workspace workspace = workspaceFor(false);
  std::vector<std::shared_ptr<const Analysis>> result;
  for (const std::filesystem::path &includer : direct) {
    if (auto analysis = workspace.analysis(includer))
      result.push_back(std::move(analysis));
  }
  return result;
}
void Server::includersChanged() {
  std::vector<std::pair<std::string, std::vector<std::shared_ptr<const Analysis>>>> includeFiles;
  {
    std::lock_guard lock(documentsMutex_);
    for (const auto &[uri, document] : documents_) {
      if (document.analysis->kind == DocumentKind::HlslInclude)
        includeFiles.emplace_back(uri, document.includers);
    }
  }
  // Only where they did change: analyzing a file tells the index of it, which calls this again when it is done.
  for (const auto &[uri, includers] : includeFiles) {
    if (includerAnalyses(uriToPath(uri)) != includers)
      reanalyze(uri);
  }
}
void Server::reanalyze(const std::string &uri) {
  std::string text;
  int version = 0;
  std::shared_ptr<const Analysis> basis;
  {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    if (it == documents_.end())
      return;
    basis = it->second.analysis;
    text = basis->text;
    version = it->second.version;
  }
  // This runs on the indexing thread as well as the main one, so an edit may be taken in while it analyzes.
  openOrChange(uri, version, std::move(text), std::move(basis));
}
json Server::codeActions(const Analysis &analysis, const std::string &uri, const json &params) {
  json actions = json::array();
  Encoding encoding;
  std::vector<std::string> global;
  {
    std::lock_guard lock(settingsMutex_);
    encoding = context_.encoding;
    global = checkOptions_.keywords;
  }
  std::vector<std::string> variant;
  {
    std::lock_guard lock(documentsMutex_);
    if (auto it = documents_.find(uri); it != documents_.end())
      variant = it->second.variant;
  }
  const json &range = params.at("range");
  size_t first = range.at("start").at("line").get<size_t>();
  size_t last = range.at("end").at("line").get<size_t>();
  auto command = [&](const std::string &title, json arguments) {
    actions.push_back({{"title", title}, {"kind", "source"}, {"command", {{"title", title}, {"command", kCheckVariant}, {"arguments", std::move(arguments)}}}});
  };
  // On a keyword set's line: compile the variant with another of its keywords.
  for (size_t u = 0; u < analysis.units.size(); ++u) {
    if (analysis.isGlsl(u))
      continue;
    for (const HlslPragma &pragma : analysis.units[u].scan.pragmas) {
      size_t line = analysis.lines.lineOf(pragma.span.begin);
      if (!isVariantPragma(pragma) || line < first || line > last)
        continue;
      std::vector<std::string> enabled = enabledKeywords(pragma, {variant, global});
      json set = json::array();
      std::string keywords;
      for (const PragmaArg &arg : pragma.args) {
        set.push_back(arg.text);
        if (!isNoKeyword(arg.text))
          keywords += (keywords.empty() ? "" : ", ") + arg.text;
      }
      std::set<std::string> offered;
      std::vector<PragmaArg> choices = pragma.args;
      if (allowsNone(pragma))
        choices.push_back({"_", {}});
      for (const PragmaArg &arg : choices) {
        bool none = isNoKeyword(arg.text);
        bool current = none ? enabled.empty() : std::find(enabled.begin(), enabled.end(), arg.text) != enabled.end();
        if (current || !offered.insert(none ? "_" : arg.text).second)
          continue;
        command(none ? "Check the variant without " + keywords : "Check the variant with " + arg.text, json::array({uri, set, none ? "_" : arg.text}));
      }
    }
  }
  if (!variant.empty())
    command("Check the default variant again", json::array({uri}));
  // A [_Prop] that names no property: declare it.
  const json diagnostics = params.value("context", json::object()).value("diagnostics", json::array());
  // Known by its code, and the property by what the diagnostic covers, so that rewording the message changes nothing.
  for (const json &diagnostic : diagnostics) {
    const json code = diagnostic.value("code", json());
    if (analysis.kind != DocumentKind::ShaderLab || !code.is_string() || code.get<std::string>() != kUndeclaredPropertyCode ||
        !diagnostic.contains("range"))
      continue;
    const json &covers = diagnostic["range"];
    size_t begin = analysis.lines.toOffset(analysis.text, {covers.at("start").at("line").get<int>(), covers.at("start").at("character").get<int>()}, encoding);
    size_t end = analysis.lines.toOffset(analysis.text, {covers.at("end").at("line").get<int>(), covers.at("end").at("character").get<int>()}, encoding);
    std::string name = begin < end ? analysis.text.substr(begin, end - begin) : std::string();
    if (name.size() >= 2 && name.front() == '[' && name.back() == ']')
      name = name.substr(1, name.size() - 2); // [_Prop]
    if (name.empty() || !isIdentStart(name[0]) || !std::all_of(name.begin(), name.end(), isIdentChar) || analysis.shader.findProperty(name))
      continue;
    const Scope *properties = nullptr;
    for (const Scope &scope : analysis.shader.scopes) {
      if (scope.kind == ScopeKind::Properties && !properties)
        properties = &scope;
    }
    if (!properties || properties->span.end == 0 || analysis.text[properties->span.end - 1] != '}')
      continue;
    // Before the '}', on a line of its own, indented as the properties before it are or one level in from the '}'.
    size_t brace = properties->span.end - 1;
    size_t lineBegin = analysis.lines.lineStart(analysis.lines.lineOf(brace));
    std::string_view beforeBrace = std::string_view(analysis.text).substr(lineBegin, brace - lineBegin);
    std::string declaration = name + " (\"" + name + "\", Float) = 0";
    Span at{brace, brace};
    std::string text = declaration + " ";
    if (trim(beforeBrace).empty()) {
      std::string indent;
      if (!analysis.shader.properties.empty()) {
        size_t start = analysis.lines.lineStart(analysis.lines.lineOf(analysis.shader.properties.back().span.begin));
        for (size_t i = start; i < analysis.text.size() && (analysis.text[i] == ' ' || analysis.text[i] == '\t'); ++i)
          indent.push_back(analysis.text[i]);
      } else {
        indent = std::string(beforeBrace) + "    ";
      }
      std::string newline = analysis.text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
      at = {lineBegin, lineBegin};
      text = indent + declaration + newline;
    }
    json edit{{"range", toRange(analysis.text, analysis.lines, at, encoding)}, {"newText", text}};
    actions.push_back({{"title", "Declare " + name + " in Properties"}, {"kind", "quickfix"}, {"diagnostics", json::array({diagnostic})},
      {"edit", {{"changes", {{uri, json::array({edit})}}}}}});
  }
  return actions;
}
void Server::executeCommand(const json &params) {
  std::string command = params.value("command", "");
  json arguments = params.value("arguments", json::array());
  if (command != kCheckVariant || arguments.empty() || !arguments[0].is_string())
    throw RequestRefused("shaderlab-ls has no command " + command + " for these arguments.");
  std::string uri = arguments[0].get<std::string>();
  {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    if (it == documents_.end())
      throw RequestRefused("The document is not open.");
    std::vector<std::string> &variant = it->second.variant;
    if (arguments.size() < 3 || !arguments[1].is_array() || !arguments[2].is_string()) {
      variant.clear();
    } else {
      std::vector<std::string> set;
      for (const json &keyword : arguments[1]) {
        if (keyword.is_string())
          set.push_back(keyword.get<std::string>());
      }
      std::erase_if(variant, [&](const std::string &entry) {
        std::string keyword = entry[0] == '!' ? entry.substr(1) : entry;
        return std::find(set.begin(), set.end(), keyword) != set.end();
      });
      std::string chosen = arguments[2].get<std::string>();
      if (isNoKeyword(chosen)) {
        for (const std::string &keyword : set) {
          if (!isNoKeyword(keyword))
            variant.push_back("!" + keyword);
        }
      } else {
        variant.push_back(chosen);
      }
    }
  }
  reanalyze(uri);
}
json Server::formatEdits(const Analysis &analysis, std::optional<std::pair<size_t, size_t>> lines) {
  Encoding encoding;
  std::string clangFormat;
  {
    std::lock_guard lock(settingsMutex_);
    encoding = context_.encoding;
    clangFormat = clangFormatPath_;
  }
  // The layout comes from the .clang-format that applies to the file, or from Unity's defaults, never from the
  // editor's tabSize/insertSpaces: those would disagree with the code inside the HLSL blocks.
  FormatOptions options = resolveStyle(analysis.path, clangFormat);
  FormatResult result = analysis.kind == DocumentKind::ShaderLab ? formatShaderLab(analysis.text, options)
                                                                 : formatCode(analysis.text, options);
  if (!result.ok)
    throw RequestRefused("shaderlab-ls can't format this file: " + result.error);
  if (result.text == analysis.text)
    return json::array();
  if (!lines) {
    return json::array({{{"range", toRange(analysis.text, analysis.lines, {0, analysis.text.size()}, encoding)}, {"newText", std::move(result.text)}}});
  }
  // A range is formatted as part of the whole file, so that it comes out as it would then, and only the changes
  // that touch its lines are kept.
  std::vector<std::string_view> from = splitLines(analysis.text);
  std::vector<std::string_view> to = splitLines(result.text);
  std::vector<size_t> offsets{0};
  for (std::string_view line : from)
    offsets.push_back(offsets.back() + line.size());
  json edits = json::array();
  for (const LineHunk &hunk : diffLines(from, to)) {
    bool touches = hunk.fromBegin == hunk.fromEnd ? hunk.fromBegin >= lines->first && hunk.fromBegin <= lines->second
                                                  : hunk.fromBegin <= lines->second && hunk.fromEnd > lines->first;
    if (!touches)
      continue;
    std::string text;
    for (size_t j = hunk.toBegin; j < hunk.toEnd; ++j)
      text += to[j];
    Span span{offsets[hunk.fromBegin], offsets[hunk.fromEnd]};
    edits.push_back({{"range", toRange(analysis.text, analysis.lines, span, encoding)}, {"newText", std::move(text)}});
  }
  return edits;
}
json Server::initialize(const json &params) {
  Encoding encoding = Encoding::Utf16;
  const json capabilities = params.value("capabilities", json::object());
  if (capabilities.contains("general") && capabilities["general"].contains("positionEncodings")) {
    for (const json &value : capabilities["general"]["positionEncodings"]) {
      if (value == "utf-8")
        encoding = Encoding::Utf8;
    }
  }
  bool snippets = false;
  try {
    snippets = capabilities.at("textDocument").at("completion").at("completionItem").value("snippetSupport", false);
  } catch (...) {
  }
  {
    std::lock_guard lock(settingsMutex_);
    context_.encoding = encoding;
    context_.snippets = snippets;
  }
  // The folders references and renames reach into: the workspace folders, or else the root of a client that
  // predates them.
  std::vector<std::filesystem::path> roots;
  if (params.contains("workspaceFolders") && params["workspaceFolders"].is_array()) {
    for (const json &folder : params["workspaceFolders"]) {
      if (folder.is_object() && folder.contains("uri") && folder["uri"].is_string())
        roots.push_back(uriToPath(folder["uri"].get<std::string>()));
    }
  } else if (params.contains("rootUri") && params["rootUri"].is_string()) {
    roots.push_back(uriToPath(params["rootUri"].get<std::string>()));
  } else if (params.contains("rootPath") && params["rootPath"].is_string()) {
    std::string path = params["rootPath"].get<std::string>();
    roots.push_back(std::filesystem::path(std::u8string(path.begin(), path.end())));
  }
  {
    std::lock_guard lock(settingsMutex_);
    roots_ = std::move(roots);
  }
  if (params.contains("initializationOptions") && params["initializationOptions"].is_object()) {
    applySettings(params["initializationOptions"]);
  }
  try {
    watching_ = capabilities.at("workspace").at("didChangeWatchedFiles").value("dynamicRegistration", false);
  } catch (...) {
  }
  {
    std::lock_guard lock(settingsMutex_);
    index_.setCacheDirectory(indexCache_.value_or(Index::defaultCacheDirectory()));
    index_.setRoots(roots_, context_.editorOverride);
  }
  CheckOptions options;
  bool tokens;
  {
    std::lock_guard lock(settingsMutex_);
    options = checkOptions_;
    tokens = semanticTokens_.shaderLab || semanticTokens_.hlsl || semanticTokens_.glsl;
  }
  if (options.compiler != CompilerChoice::None)
    notify("window/logMessage", compilerLog(options));
  json result = {
    {"capabilities",
      {
        {"positionEncoding", encoding == Encoding::Utf8 ? "utf-8" : "utf-16"},
        {"textDocumentSync", {{"openClose", true}, {"change", 1}, {"save", {{"includeText", false}}}}},
        {"completionProvider", {{"triggerCharacters", {"[", "\"", "#", "."}}}},
        {"hoverProvider", true},
        {"signatureHelpProvider", {{"triggerCharacters", {"(", ","}}}},
        {"workspaceSymbolProvider", true},
        {"definitionProvider", true},
        {"documentSymbolProvider", true},
        {"referencesProvider", true},
        {"documentHighlightProvider", true},
        {"renameProvider", {{"prepareProvider", true}}},
        {"documentFormattingProvider", true},
        {"documentRangeFormattingProvider", true},
        {"codeActionProvider", {{"codeActionKinds", {"quickfix", "source"}}}},
        {"executeCommandProvider", {{"commands", {kCheckVariant}}}},
        {"workspace", {{"workspaceFolders", {{"supported", true}, {"changeNotifications", true}}}}},
      }},
    {"serverInfo", {{"name", "shaderlab-ls"}, {"version", SHADERLAB_LS_VERSION}}},
  };
  // For an editor with no grammar of its own for ShaderLab and HLSL. One that has a tree-sitter grammar for some of
  // them turns those off, rather than have the two paint over each other.
  if (tokens)
    result["capabilities"]["semanticTokensProvider"] = {{"legend", semanticTokensLegend()}, {"full", true}};
  return result;
}
// {
//   "unityEditorPath": "C:/Program Files/Unity/Hub/Editor/6000.6.0f1/Editor",
//   "clangFormatPath": "C:/Program Files/LLVM/bin/clang-format.exe",
//   "dxcPath": "/opt/dxc/lib/libdxcompiler.so",
//   "keywords": ["_NORMALMAP"],
//   "defines": ["MY_DEFINE", "OTHER=2"],
//   "platform": "vulkan-android",
//   "diagnostics": { "compiler": "auto", "delay": 400 },
//   "semanticTokens": true or { "shaderlab": false, "hlsl": true, "glsl": false }
// }
void Server::applySettings(const json &settings) {
  std::lock_guard lock(settingsMutex_);
  if (settings.contains("unityEditorPath") && settings["unityEditorPath"].is_string()) {
    std::string path = settings["unityEditorPath"].get<std::string>();
    context_.editorOverride = std::filesystem::path(std::u8string(path.begin(), path.end()));
    checkOptions_.editorOverride = context_.editorOverride;
  }
  if (settings.contains("clangFormatPath") && settings["clangFormatPath"].is_string()) {
    clangFormatPath_ = settings["clangFormatPath"].get<std::string>();
  }
  // true or absent: the user's cache folder; false: none; a string: that folder. Read at initialize.
  if (settings.contains("indexCache")) {
    const json &cache = settings["indexCache"];
    if (cache.is_boolean())
      indexCache_ = cache.get<bool>() ? Index::defaultCacheDirectory() : std::filesystem::path();
    else if (cache.is_string()) {
      std::string folder = cache.get<std::string>();
      indexCache_ = std::filesystem::path(std::u8string(folder.begin(), folder.end()));
    }
  }
  // All languages or each on its own. Whether the server offers them at all is decided at initialize, by whether any
  // is on then.
  if (settings.contains("semanticTokens")) {
    const json &tokens = settings["semanticTokens"];
    if (tokens.is_boolean()) {
      semanticTokens_ = {tokens.get<bool>(), tokens.get<bool>(), tokens.get<bool>()};
    } else if (tokens.is_object()) {
      auto read = [&](const char *language, bool &on) {
        if (tokens.contains(language) && tokens[language].is_boolean())
          on = tokens[language].get<bool>();
      };
      read("shaderlab", semanticTokens_.shaderLab);
      read("hlsl", semanticTokens_.hlsl);
      read("glsl", semanticTokens_.glsl);
    }
  }
  if (settings.contains("dxcPath") && settings["dxcPath"].is_string()) {
    std::string path = settings["dxcPath"].get<std::string>();
    checkOptions_.dxcLibrary = std::filesystem::path(std::u8string(path.begin(), path.end()));
  }
  if (settings.contains("keywords") && settings["keywords"].is_array()) {
    checkOptions_.keywords.clear();
    for (const json &keyword : settings["keywords"]) {
      if (keyword.is_string())
        checkOptions_.keywords.push_back(keyword.get<std::string>());
    }
  }
  if (settings.contains("defines") && settings["defines"].is_array()) {
    checkOptions_.defines.clear();
    for (const json &define : settings["defines"]) {
      if (!define.is_string())
        continue;
      std::string text = define.get<std::string>();
      size_t equals = text.find('=');
      checkOptions_.defines.push_back(equals == std::string::npos ? ShaderDefine{text, "1"}
                                                                  : ShaderDefine{text.substr(0, equals), text.substr(equals + 1)});
    }
  }
  if (settings.contains("platform") && settings["platform"].is_string())
    checkOptions_.platform = settings["platform"].get<std::string>();
  if (settings.contains("diagnostics") && settings["diagnostics"].is_object()) {
    const json &diagnostics = settings["diagnostics"];
    if (diagnostics.contains("compiler") && diagnostics["compiler"].is_string()) {
      std::string choice = diagnostics["compiler"].get<std::string>();
      checkOptions_.compiler = choice == "fxc"    ? CompilerChoice::Fxc
                               : choice == "dxc"  ? CompilerChoice::Dxc
                               : choice == "none" ? CompilerChoice::None
                                                  : CompilerChoice::Auto;
    }
    // The switch this setting replaced.
    if (diagnostics.contains("fxc") && diagnostics["fxc"] == false)
      checkOptions_.compiler = CompilerChoice::None;
    // Checked like every other setting: json::value() throws on a value of the wrong type, which would stop the
    // settings after it from applying, and fail initialize outright.
    if (diagnostics.contains("delay") && diagnostics["delay"].is_number())
      debounce_ = std::chrono::milliseconds(std::max(0, diagnostics["delay"].get<int>()));
  }
}
AnalyzeOptions Server::analyzeOptions(const std::vector<std::string> &variant) {
  std::lock_guard lock(settingsMutex_);
  AnalyzeOptions options;
  options.variant = {variant, checkOptions_.keywords};
  options.defines = checkOptions_.defines;
  options.editorOverride = checkOptions_.editorOverride;
  options.platform = checkOptions_.platform;
  return options;
}
void Server::openOrChange(const std::string &uri, int version, std::string text, std::shared_ptr<const Analysis> basis) {
  std::vector<std::string> variant;
  {
    std::lock_guard lock(documentsMutex_);
    if (auto it = documents_.find(uri); it != documents_.end())
      variant = it->second.variant;
  }
  AnalyzeOptions options = analyzeOptions(variant);
  options.includers = includerAnalyses(uriToPath(uri));
  std::vector<std::shared_ptr<const Analysis>> includers = options.includers;
  auto analysis = analyze(uriToPath(uri), std::move(text), options);
  {
    std::lock_guard lock(documentsMutex_);
    if (basis) {
      auto it = documents_.find(uri);
      if (it == documents_.end() || it->second.analysis != basis)
        return; // closed, or edited, while this was analyzed
    }
    Document &doc = documents_[uri];
    // The last compile's diagnostics are published with this text until the next compile replaces them, so they
    // are moved with the edit rather than left where they were in the old text.
    if (doc.analysis)
      followEdit(doc.hlsl, doc.analysis->text, analysis->text);
    doc.version = version;
    doc.analysis = analysis;
    doc.includers = std::move(includers);
  }
  index_.documentChanged(analysis);
  // A document from outside the workspace folders brings its Unity project into the index.
  {
    std::filesystem::path editorOverride;
    bool outside;
    {
      std::lock_guard lock(settingsMutex_);
      editorOverride = context_.editorOverride;
      outside = !Workspace(roots_, {}).contains(analysis->path);
    }
    if (outside) {
      auto project = UnityProject::forFile(analysis->path, editorOverride);
      if (!project->root().empty())
        index_.addRoot(project->root());
    }
  }
  publish(uri);
  std::chrono::milliseconds delay;
  {
    std::lock_guard lock(settingsMutex_);
    delay = debounce_;
  }
  schedule(uri, delay);
}
void Server::publish(const std::string &uri) {
  Encoding encoding;
  {
    std::lock_guard lock(settingsMutex_);
    encoding = context_.encoding;
  }
  json diagnostics = json::array();
  int version = 0;
  {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    if (it == documents_.end())
      return;
    const Analysis &analysis = *it->second.analysis;
    version = it->second.version;
    for (const Diagnostic &diagnostic : analysis.diagnostics)
      diagnostics.push_back(diagnosticJson(analysis, diagnostic, encoding));
    for (const Diagnostic &diagnostic : it->second.hlsl)
      diagnostics.push_back(diagnosticJson(analysis, diagnostic, encoding));
  }
  notify("textDocument/publishDiagnostics", {{"uri", uri}, {"version", version}, {"diagnostics", std::move(diagnostics)}});
}
void Server::schedule(const std::string &uri, std::chrono::milliseconds delay) {
  CheckOptions options;
  {
    std::lock_guard lock(settingsMutex_);
    options = checkOptions_;
  }
  if (!canCompileHlsl(uriToPath(uri), options))
    return;
  {
    std::lock_guard lock(workerMutex_);
    pending_[uri] = std::chrono::steady_clock::now() + delay;
  }
  workerWake_.notify_all();
}
void Server::workerLoop() {
  std::unique_lock lock(workerMutex_);
  while (!stopping_) {
    if (pending_.empty()) {
      workerWake_.wait(lock);
      continue;
    }
    auto next = std::min_element(pending_.begin(), pending_.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
    if (std::chrono::steady_clock::now() < next->second) {
      workerWake_.wait_until(lock, next->second);
      continue;
    }
    std::string uri = next->first;
    pending_.erase(next);
    lock.unlock();
    try {
      runCheck(uri);
    } catch (const std::exception &e) {
      std::fprintf(stderr, "shaderlab-ls: HLSL check failed: %s\n", e.what());
    }
    lock.lock();
  }
}
void Server::runCheck(const std::string &uri) {
  std::shared_ptr<const Analysis> analysis;
  int version = 0;
  {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    if (it == documents_.end())
      return;
    analysis = it->second.analysis;
    version = it->second.version;
  }
  CheckOptions options;
  {
    std::lock_guard lock(settingsMutex_);
    options = checkOptions_;
  }
  std::function<bool()> cancelled = [&] {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    return it == documents_.end() || it->second.analysis != analysis;
  };
  {
    std::lock_guard lock(documentsMutex_);
    if (auto it = documents_.find(uri); it != documents_.end())
      options.variant = it->second.variant;
  }
  std::vector<Diagnostic> diagnostics = checkHlsl(*analysis, options, cancelled);
  // A variant other than the default is named on what it reports, so it is not mistaken for the default's.
  if (!options.variant.empty()) {
    std::string keywords;
    for (const std::string &keyword : options.variant)
      keywords += (keywords.empty() ? "" : ", ") + (keyword[0] == '!' ? "no " + keyword.substr(1) : keyword);
    for (Diagnostic &diagnostic : diagnostics)
      diagnostic.message += " [variant: " + keywords + "]";
  }
  {
    std::lock_guard lock(documentsMutex_);
    auto it = documents_.find(uri);
    if (it == documents_.end() || it->second.analysis != analysis || it->second.version != version)
      return;
    it->second.hlsl = std::move(diagnostics);
  }
  publish(uri);
}
} // namespace sls
