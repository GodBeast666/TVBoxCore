# 使用示例

## 1. 最小可用流程

```cpp
#include <tvbox_core.h>

void* engine = tvbox_create();

if (tvbox_load_source(engine, "demo", "示例源", "D:/spiders/demo.jar", "") != 0) {
    printf("加载失败：%s\n", tvbox_last_error(engine));
    tvbox_destroy(engine);
    return;
}

const char* home = tvbox_home_content(engine, "demo", 1);
printf("%s\n", home);

tvbox_destroy(engine);
```

## 2. 从配置 JSON 批量加载

```cpp
std::string config = ReadFile("config.json");
tvbox_load_config(engine, config.c_str());
printf("已加载：%s\n", tvbox_source_keys(engine));
```

配置中的 `api` 可以是本地路径，也可以是 `http(s)` 地址 —— 后者会下载到
`cache_dir` 后复用。

## 3. 搜索与播放

```cpp
const char* found = tvbox_search_content(engine, "demo", "流浪地球", 0);
const char* play  = tvbox_player_content(engine, "demo", "线路1", "12345");
```

返回值是 JSON 文本，可直接交给上层解析，或用项目自带的 `JsonParser`：

```cpp
tvbox::JsonValue root = tvbox::JsonParser::parse(play);
std::string url = root.stringAt("url");
```

## 4. 打开日志排查问题

```cpp
tvbox_set_option(engine, "log_level", "debug");
tvbox_set_option(engine, "log_file", "tvbox.log");
```

日志会记录 Spider 类定位、未实现的内置方法、解释器错误等关键信息。

## 5. 处理签名异常的源站

TVBox 源站普遍使用自签证书，默认不校验证书：

```cpp
tvbox_set_option(engine, "verify_ssl", "0");   // 默认值
```

若有安全要求，可设为 `"1"` 开启校验（部分源会因此不可用）。
