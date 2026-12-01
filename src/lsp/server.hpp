#pragma once
#include <analysis/analysis.hpp>
#include <analysis/hlsl_check.hpp>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <index/index.hpp>
#include <lsp/features.hpp>
#include <lsp/transport.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
namespace sls {
class Server {
public:
  explicit Server(Transport &transport);
  ~Server();
  // Runs until "exit". Returns the process exit code.
  int run();
private:
  struct Document {
    int version = 0;
    std::shared_ptr<const Analysis> analysis;
    std::vector<Diagnostic> hlsl; // from the last compile
    std::vector<std::string> variant; // keywords chosen for this document with a code action
    std::vector<std::shared_ptr<const Analysis>> includers; // an include file's, as it was analyzed with them
  };
  void dispatch(const nlohmann::json &message);
  nlohmann::json initialize(const nlohmann::json &params);
  void applySettings(const nlohmann::json &settings);
  // The edits that format the document, or only its lines [first, last] when given. Throws RequestRefused when the
  // file can't be formatted.
  nlohmann::json formatEdits(const Analysis &analysis, std::optional<std::pair<size_t, size_t>> lines);
  // The files around `analysis` as the editor has them, for references and renames.
  // `wait`: give the index time to finish its first crawl, for a question about the whole workspace.
  Workspace workspaceFor(bool wait);
  // For an include file: its includers' files, from the index, which declare what it uses without including it.
  std::vector<std::shared_ptr<const CachedFile>> outerContext(const std::shared_ptr<const Analysis> &analysis);
  // Asks the client to report changes to shader files, when it can.
  void watchFiles();
  void request(const std::string &method, nlohmann::json params);
  // Analyzes the text and makes it the document's. With `basis`, the analysis the text was taken from, only if the
  // document still has that analysis by then: an edit that came in meanwhile is newer, and is not to be replaced.
  void openOrChange(const std::string &uri, int version, std::string text, std::shared_ptr<const Analysis> basis = nullptr);
  // Analyzes an open document again as it is, after its variant or the settings changed.
  void reanalyze(const std::string &uri);
  AnalyzeOptions analyzeOptions(const std::vector<std::string> &variant);
  // The programs that include an include file directly, from the index, which its #if directives are worked out in.
  // None when there are more than a few: their code could not be faded for certain without checking every one.
  std::vector<std::shared_ptr<const Analysis>> includerAnalyses(const std::filesystem::path &path);
  // Analyzes the open include files again whose includers changed.
  void includersChanged();
  nlohmann::json codeActions(const Analysis &analysis, const std::string &uri, const nlohmann::json &params);
  void executeCommand(const nlohmann::json &params);
  void publish(const std::string &uri);
  void schedule(const std::string &uri, std::chrono::milliseconds delay);
  void workerLoop();
  void runCheck(const std::string &uri);
  std::shared_ptr<const Analysis> snapshot(const std::string &uri);
  // Answers request `id` on the request thread, with what `work` returns, so that a request that waits on the index
  // or on clang-format holds up nothing else: edits go on being taken in meanwhile. For a document request, `uri`
  // and `version` are the document as it was when the request came in, and a request whose document has changed
  // since is answered with ContentModified rather than for text the client no longer has.
  void defer(const nlohmann::json &id, std::function<nlohmann::json()> work, std::string uri = {}, int version = 0);
  void requestLoop();
  // The version of an open document, or nothing when it isn't open.
  std::optional<int> documentVersion(const std::string &uri);
  void respond(const nlohmann::json &id, nlohmann::json result);
  void respondError(const nlohmann::json &id, int code, const std::string &message);
  void notify(const std::string &method, nlohmann::json params);
  Transport &transport_;
  bool initialized_ = false;
  bool shutdownRequested_ = false;
  bool exit_ = false;
  std::mutex settingsMutex_;
  FeatureContext context_;
  CheckOptions checkOptions_;
  std::string clangFormatPath_; // empty: clang-format from PATH
  std::vector<std::filesystem::path> roots_; // workspace folders
  struct {
    bool shaderLab = true;
    bool hlsl = true; // .hlsl, .cginc, .hlslinc, .compute
    bool glsl = true;
  } semanticTokens_;
  std::chrono::milliseconds debounce_{400};
  std::mutex documentsMutex_;
  std::map<std::string, Document> documents_;
  std::mutex workerMutex_;
  std::condition_variable workerWake_;
  std::map<std::string, std::chrono::steady_clock::time_point> pending_;
  bool stopping_ = false;
  std::thread worker_;
  // The requests waiting for the request thread, and the ones of them $/cancelRequest asked to drop, by their ids'
  // JSON text.
  std::mutex requestsMutex_;
  std::condition_variable requestsWake_;
  std::deque<std::function<void()>> requests_;
  std::set<std::string> queued_;
  std::set<std::string> cancelled_;
  bool requestsStopping_ = false;
  std::thread requestThread_;
  bool watching_ = false; // the client reports file changes
  std::optional<std::filesystem::path> indexCache_; // the indexCache setting: a folder, or empty for none
  int nextRequest_ = 1;
  std::mutex outerMutex_;
  struct Outer {
    std::vector<std::shared_ptr<const Analysis>> includers; // the versions it was worked out from
    std::vector<std::shared_ptr<const CachedFile>> files;
  };
  std::map<std::string, Outer> outerCache_;
  // Last, so that it is destroyed first: its thread calls back into the server.
  Index index_;
};
} // namespace sls
