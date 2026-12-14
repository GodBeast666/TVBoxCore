#pragma once

#include <memory>
#include <string>
#include <vector>

#include "dex/dex_bundle.h"
#include "http/http_client.h"
#include "interpreter/bytecode_interpreter.h"
#include "interpreter/object_heap.h"
#include "spider/source.h"
#include "spider/spider_context.h"
#include "spider/spider_interface.h"

namespace tvbox {

// 一个已加载的源：持有 dex、对象堆、解释器与 Spider 实例
class SpiderSource : public ISource {
public:
    SpiderSource();
    ~SpiderSource() override;

    SpiderSource(const SpiderSource&) = delete;
    SpiderSource& operator=(const SpiderSource&) = delete;

    // base_context 会按源复制一份，并绑定独立的 HttpClient
    bool load(const SourceConfig& config, const SpiderContext& base_context,
              std::string* error = nullptr);

    // ---- ISource ----
    const char* kind() const override { return "jar"; }
    std::string homeContent(bool filter) override;
    std::string homeVideoContent() override;
    std::string liveContent(const std::string& url) override;
    std::string categoryContent(const std::string& tid, const std::string& page,
                                bool filter, const std::string& extend_json) override;
    std::string detailContent(const std::vector<std::string>& ids) override;
    std::string searchContent(const std::string& keyword, bool quick,
                              const std::string& page) override;
    std::string playerContent(const std::string& flag, const std::string& id,
                              const std::vector<std::string>& vip_flags) override;

    const SourceConfig& config() const override { return config_; }
    const std::string& lastError() const override { return last_error_; }

    Spider* spider() { return spider_.get(); }
    const std::string& className() const { return class_descriptor_; }

    BytecodeInterpreter* interpreter() { return interpreter_.get(); }
    HttpClient& http() { return *http_; }

private:
    SourceConfig config_;
    SpiderContext context_;

    std::unique_ptr<HttpClient> http_;
    std::shared_ptr<const DexBundle> dex_bundle_;
    std::unique_ptr<ObjectHeap> heap_;
    std::unique_ptr<BytecodeInterpreter> interpreter_;
    std::unique_ptr<Spider> spider_;

    std::string class_descriptor_;
    std::string last_error_;
};

} // namespace tvbox
