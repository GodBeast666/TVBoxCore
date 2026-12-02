# Spider 接口约定

## 方法签名

TVBoxCore 按方法名和签名匹配。搜索优先使用三参签名，只有两参签名存在时会回退：

```java
void   init(Context context, String extend);
void   initApi(SpiderApi api);
String homeContent(boolean filter);
String homeVideoContent();
String liveContent(String url);
String categoryContent(String tid, String pg, boolean filter, HashMap<String,String> extend);
String detailContent(List<String> ids);
String searchContent(String key, boolean quick);
String searchContent(String key, boolean quick, String page);
String playerContent(String flag, String id, List<String> vipFlags);
void   destroy();
```

业务方法找不到匹配签名时，C API 返回 `NULL`，可通过 `tvbox_last_error` 获取缺失的方法名和签名。

Core 在 `init` 之后调用可选的公开 `initApi(SpiderApi)`。初始化钩子失败会写入日志，源仍可加载。桌面兼容方法包括 `getAddress`、`getPort`、`getScreenOrientation`、`log`、`webParse` 和 `multiReq`。`log` 仅记录调用事件，避免写入 Spider 提供的正文。`webParse` 生成 `proxy://` 请求，实际解析和转发仍需要宿主支持。

`multiReq(JsonArray)` 支持最多六路并发，按输入中的请求对象顺序返回结果。支持 GET、POST、表单和请求头。响应正文中的 JSON 对象和数组会嵌入结果，其余作为字符串保留。无效请求和传输失败返回空字符串项。非对象元素会跳过，空数组和 `null` 会返回空字符串。Gson 兼容范围为解析 JSON 数组，以及用 `JsonArray.add` 和 `JsonObject.addProperty(String, String)` 构造请求对象。

## 返回的 JSON 结构

**homeContent**

```json
{
  "class": [{"type_id": "1", "type_name": "电影"}],
  "filters": {"1": [{"key": "area", "name": "地区", "value": [{"n": "全部", "v": ""}]}]}
}
```

**categoryContent / searchContent**

```json
{
  "page": 1,
  "pagecount": 10,
  "limit": 20,
  "total": 200,
  "list": [{"vod_id": "1", "vod_name": "片名", "vod_pic": "封面", "vod_remarks": "更新至12集"}]
}
```

**detailContent**

```json
{
  "list": [{
    "vod_id": "1",
    "vod_name": "片名",
    "vod_play_from": "线路1$$$线路2",
    "vod_play_url": "第1集$url1#第2集$url2$$$第1集$url3"
  }]
}
```

**playerContent**

```json
{"parse": 0, "url": "https://...m3u8", "header": {"Referer": "https://..."}}
```

`parse` 为 1 时表示需要嗅探/解析，`url` 是待解析的页面地址。

## Spider 类的识别

加载时按 `classes.dex`、`classes2.dex` 的顺序索引同一 JAR 内的类。实现或继承 `homeContent(boolean)` 的具体类可以作为入口。配置中的 `csp_` 类名可匹配任意 DEX。无匹配时，从首个有候选的 DEX 中选择，优先选择类名含 `Spider` 的候选。

每个栈帧使用其方法所属 DEX 的字符串、类型、方法和字段索引。解释器按类名跨 DEX 查找定义，并在同一源内共享对象堆、静态字段和异常状态。重复类使用前序 DEX 的定义。

## DEX 动态调用

`invoke-custom` 及其 `/range` 形式支持 `StringConcatFactory`、`LambdaMetafactory.metafactory` 和使用固定参数、返回 `ConstantCallSite` 的 JAR 内 bootstrap。普通 bootstrap 的目标按指令位置缓存。`invoke-polymorphic` 的两种形式支持 `MethodHandle.invoke` 和 `invokeExact`，包括 DEX 方法或字段句柄，以及调用点签名驱动的基础类型转换。还可读取 `const-method-handle` 和 `const-method-type`。

- `MutableCallSite` 和 `VolatileCallSite` 支持读取和更换目标。已链接的 `invoke-custom` 和 `dynamicInvoker()` 会使用当前目标。
- `LambdaMetafactory.altMetafactory` 支持标记接口、bridge 签名和 `Serializable` 类型标记。字节数组对象流支持连续读写多个 `SerializedLambda`、重用 Lambda 引用和 `reset()`。支持字符串、基本类型包装值和空值捕获，恢复时调用同一 DEX JAR 中的 `$deserializeLambda$`。任意对象图仍待扩展。
- 运行时句柄增加 `permuteArguments`、`dropArguments`、`filterArguments` 和 `guardWithTest`。DEX 查找增加字段 getter/setter、`findSpecial`、`findClass`、`accessClass`、`privateLookupIn`、`Lookup.in` 和 `dropLookupMode`，按类、包和查找权限检查访问。跨模块、类加载器与 nestmate 访问仍待扩展。
- 同一 DEX JAR 的 `java.lang.reflect` 支持查找与访问方法、构造器和字段，包含 `setAccessible`、`trySetAccessible`、基本类型的宽化，以及 `InvocationTargetException` 的原始异常。
- `VarHandle` 支持 DEX 字段、数组元素、`byte[]` 和 `ByteBuffer` 视图。视图按字节索引，支持大小端、切片、对齐和只读检查。`allocateDirect` 分配原生字节存储，切片和副本共享该存储。
- 同一解释器中的 Java 工作线程分别持有调用栈，共享对象堆与静态字段。执行锁提供比 acquire/release 更强的顺序，并覆盖原子读改写。支持对象监视器、`synchronized` 和受宿主时限约束的 `Object.wait/notify`。工作线程在宿主调用结束前收尾。完整 Java 线程生命周期与弱内存模式的差异仍待扩展。

完整 Java 对象字符串转换仍待扩展。未支持的调用点诊断包含 DEX 条目、方法签名和指令位置。

## 宿主提供的能力

Java 侧通过 `InterpreterHost` 访问宿主：

```cpp
class InterpreterHost {
    JavaObject* newObject(const std::string& class_name);
    JavaList*   newList();
    JavaMap*    newMap();
    JavaArray*  newArray(ValueType type, size_t size);
    JavaStringBuilder* newStringBuilder(const std::string& initial);
    Value       callMethod(const std::string& cls, const std::string& name,
                           const std::string& desc, const std::vector<Value>& args);
    void        throwException(const std::string& cls, const std::string& message);
    ObjectHeap& heap();
};
```

新增内置方法时，在 `src/runtime/java_*.cpp` 里注册即可，无需改动解释器。
