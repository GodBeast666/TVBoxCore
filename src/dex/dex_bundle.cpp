#include "dex/dex_bundle.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

#include "dex/jar_reader.h"
#include "dex/arm64_elf.h"
#include "utils/file_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

constexpr size_t kMaxEmbeddedDexArchiveSize = 64u << 20;

uint8_t decodeGuardByte(uint8_t byte) {
    switch (byte) {
        case 1: case 2: case 5: case 6: return static_cast<uint8_t>(byte ^ 7);
        default: return byte;
    }
}

uint8_t decodeRotatedGuardByte(uint8_t byte) {
    switch (byte) {
        case 2: return 43;
        case 4: return 171;
        case 8: return 173;
        case 9: return 174;
        default: {
            const unsigned value = byte ^ 0x5f;
            return static_cast<uint8_t>((value >> 1) | (value << 7));
        }
    }
}

using GuardDecoder = uint8_t (*)(uint8_t);

bool hasGuardArchiveFooter(const std::vector<uint8_t>& bytes, GuardDecoder decode) {
    constexpr size_t footer_size = 22;
    constexpr size_t max_comment_size = 65535;
    constexpr std::string_view local_header = "PK\x03\x04";
    constexpr std::string_view signature = "PK\x05\x06";
    constexpr std::string_view directory_header = "PK\x01\x02";
    const auto matches = [&](size_t offset, std::string_view magic) {
        return std::equal(magic.begin(), magic.end(), bytes.begin() + offset,
                          [&](char expected, uint8_t encoded) { return expected == decode(encoded); });
    };
    if (bytes.size() < footer_size || !matches(0, local_header)) return false;
    const auto last = bytes.size() - footer_size;
    const auto first = last - std::min(last, max_comment_size);
    for (size_t offset = last;; --offset) {
        if (matches(offset, signature)) {
            const auto read = [&](size_t field, size_t width) {
                uint32_t value = 0;
                for (size_t i = 0; i < width; ++i) {
                    value |= static_cast<uint32_t>(decode(bytes[offset + field + i])) << (8 * i);
                }
                return value;
            };
            const size_t directory = read(16, 4);
            const size_t directory_size = read(12, 4);
            if (read(20, 2) == last - offset && directory_size >= 46 &&
                directory < offset && directory_size == offset - directory &&
                matches(directory, directory_header)) return true;
        }
        if (offset == first) return false;
    }
}

void appendBuiltinParents(const std::string& type, std::vector<std::string>& parents) {
    if (type == "Ljava/lang/UnsatisfiedLinkError;" || type == "Ljava/lang/NoClassDefFoundError;" ||
        type == "Ljava/lang/ExceptionInInitializerError;" ||
        type == "Ljava/lang/BootstrapMethodError;" || type == "Ljava/lang/ClassCircularityError;" ||
        type == "Ljava/lang/IncompatibleClassChangeError;") {
        parents.emplace_back("Ljava/lang/LinkageError;");
    } else if (type == "Ljava/lang/AbstractMethodError;" || type == "Ljava/lang/NoSuchMethodError;") {
        parents.emplace_back("Ljava/lang/IncompatibleClassChangeError;");
    } else if (type == "Ljava/lang/OutOfMemoryError;" || type == "Ljava/lang/StackOverflowError;") {
        parents.emplace_back("Ljava/lang/VirtualMachineError;");
    } else if (type == "Ljava/lang/LinkageError;" || type == "Ljava/lang/VirtualMachineError;" ||
               type == "Ljava/lang/AssertionError;" || type == "Ljava/lang/ThreadDeath;") {
        parents.emplace_back("Ljava/lang/Error;");
    } else if (type == "Ljava/lang/Error;" || type == "Ljava/lang/Exception;") {
        parents.emplace_back("Ljava/lang/Throwable;");
    } else if (type == "Landroid/content/pm/PackageManager$NameNotFoundException;") {
        parents.emplace_back("Landroid/util/AndroidException;");
    } else if (type == "Lcom/google/zxing/BarcodeFormat;" || type == "Lcom/google/zxing/EncodeHintType;" ||
               type == "Lcom/google/zxing/qrcode/decoder/ErrorCorrectionLevel;") {
        parents.emplace_back("Ljava/lang/Enum;");
    } else if (type == "Landroid/util/AndroidException;" || type == "Ljava/lang/RuntimeException;" ||
               type == "Ljava/io/IOException;" ||
               type == "Lcom/google/zxing/WriterException;" || type == "Lorg/json/JSONException;" || type == "Ljava/util/zip/DataFormatException;" ||
               type == "Ljava/lang/InterruptedException;" || type == "Ljava/util/concurrent/ExecutionException;" ||
               type == "Ljava/util/concurrent/TimeoutException;") {
        parents.emplace_back("Ljava/lang/Exception;");
    } else if (type == "Ljava/lang/NullPointerException;" || type == "Ljava/lang/IllegalArgumentException;" ||
               type == "Ljava/lang/IllegalStateException;" || type == "Ljava/lang/UnsupportedOperationException;" ||
               type == "Ljava/lang/ClassCastException;" || type == "Ljava/lang/SecurityException;" ||
               type == "Ljava/lang/IndexOutOfBoundsException;" || type == "Ljava/lang/ArithmeticException;" ||
               type == "Landroid/content/ActivityNotFoundException;") {
        parents.emplace_back("Ljava/lang/RuntimeException;");
    } else if (type == "Ljava/lang/ArrayIndexOutOfBoundsException;" || type == "Ljava/lang/StringIndexOutOfBoundsException;") {
        parents.emplace_back("Ljava/lang/IndexOutOfBoundsException;");
    } else if (type == "Ljava/lang/NumberFormatException;") {
        parents.emplace_back("Ljava/lang/IllegalArgumentException;");
    } else if (type == "Ljava/io/FileNotFoundException;" || type == "Ljava/net/UnknownHostException;" ||
               type == "Ljava/io/EOFException;" || type == "Ljava/util/zip/ZipException;") {
        parents.emplace_back("Ljava/io/IOException;");
    } else if (type == "Ljava/security/SecureRandom;") {
        parents.emplace_back("Ljava/util/Random;");
    } else if (type == "Ljava/io/StringReader;" || type == "Ljava/io/BufferedReader;" ||
               type == "Ljava/io/InputStreamReader;") {
        parents.emplace_back("Ljava/io/Reader;");
    } else if (type == "Ljava/util/zip/ZipInputStream;" || type == "Ljava/util/zip/GZIPInputStream;") {
        parents.emplace_back("Ljava/util/zip/InflaterInputStream;");
    } else if (type == "Ljava/util/zip/InflaterInputStream;") {
        parents.emplace_back("Ljava/io/FilterInputStream;");
    } else if (type == "Ljava/io/ByteArrayInputStream;" || type == "Ljava/io/FileInputStream;" ||
               type == "Ljava/io/FilterInputStream;") {
        parents.emplace_back("Ljava/io/InputStream;");
    } else if (type == "Ljava/io/BufferedOutputStream;" || type == "Ljava/io/DataOutputStream;") {
        parents.emplace_back("Ljava/io/FilterOutputStream;");
        if (type == "Ljava/io/DataOutputStream;") parents.emplace_back("Ljava/io/DataOutput;");
    } else if (type == "Ljava/io/FilterOutputStream;" || type == "Ljava/io/FileOutputStream;" ||
               type == "Ljava/io/ByteArrayOutputStream;") {
        parents.emplace_back("Ljava/io/OutputStream;");
    } else if (type == "Ljava/io/OutputStream;") {
        parents.emplace_back("Ljava/io/Closeable;");
        parents.emplace_back("Ljava/io/Flushable;");
    } else if (type == "Ljava/io/InputStream;") {
        parents.emplace_back("Ljava/io/Closeable;");
    } else if (type == "Ljava/io/FileWriter;") {
        parents.emplace_back("Ljava/io/OutputStreamWriter;");
    } else if (type == "Ljava/io/BufferedWriter;" || type == "Ljava/io/OutputStreamWriter;") {
        parents.emplace_back("Ljava/io/Writer;");
    } else if (type == "Ljava/io/Writer;") {
        parents.emplace_back("Ljava/io/Closeable;");
        parents.emplace_back("Ljava/io/Flushable;");
        parents.emplace_back("Ljava/lang/Appendable;");
    } else if (type == "Ljava/io/Closeable;") {
        parents.emplace_back("Ljava/lang/AutoCloseable;");
    } else if (type == "Ljava/net/BindException;" || type == "Ljava/net/ConnectException;") {
        parents.emplace_back("Ljava/net/SocketException;");
    } else if (type == "Ljava/net/SocketException;" || type == "Ljava/io/InterruptedIOException;") {
        parents.emplace_back("Ljava/io/IOException;");
    } else if (type == "Ljava/net/SocketTimeoutException;") {
        parents.emplace_back("Ljava/io/InterruptedIOException;");
    } else if (type == "Ljava/nio/charset/MalformedInputException;" || type == "Ljava/nio/charset/UnmappableCharacterException;") {
        parents.emplace_back("Ljava/nio/charset/CharacterCodingException;");
    } else if (type == "Ljava/nio/charset/CharacterCodingException;" || type == "Ljava/io/UnsupportedEncodingException;") {
        parents.emplace_back("Ljava/io/IOException;");
    } else if (type == "Ljavax/net/ssl/X509TrustManager;") {
        parents.emplace_back("Ljavax/net/ssl/TrustManager;");
    } else if (type == "Ljava/net/InetSocketAddress;") {
        parents.emplace_back("Ljava/net/SocketAddress;");
    } else if (type == "Ljavax/net/ssl/SSLSocketFactory;") {
        parents.emplace_back("Ljavax/net/SocketFactory;");
    } else if (type == "Ljavax/net/ssl/SSLSocket;") {
        parents.emplace_back("Ljava/net/Socket;");
    } else if (type == "Landroid/widget/FrameLayout;" || type == "Landroid/widget/LinearLayout;") {
        parents.emplace_back("Landroid/view/ViewGroup;");
    } else if (type == "Landroid/view/ViewGroup;" || type == "Landroid/widget/ImageView;" ||
               type == "Landroid/widget/TextView;" || type == "Landroid/widget/ProgressBar;") {
        parents.emplace_back("Landroid/view/View;");
    } else if (type == "Landroid/widget/EditText;" || type == "Landroid/widget/Button;") {
        parents.emplace_back("Landroid/widget/TextView;");
    } else if (type == "Landroid/widget/FrameLayout$LayoutParams;" || type == "Landroid/widget/LinearLayout$LayoutParams;") {
        parents.emplace_back("Landroid/view/ViewGroup$MarginLayoutParams;");
    } else if (type == "Landroid/view/ViewGroup$MarginLayoutParams;") {
        parents.emplace_back("Landroid/view/ViewGroup$LayoutParams;");
    } else if (type == "Landroid/app/AlertDialog;") {
        parents.emplace_back("Landroid/app/Dialog;");
    } else if (type == "Landroid/app/Dialog;") {
        parents.emplace_back("Landroid/content/DialogInterface;");
    } else if (type == "Landroid/graphics/drawable/StateListDrawable;") {
        parents.emplace_back("Landroid/graphics/drawable/DrawableContainer;");
    } else if (type == "Landroid/graphics/drawable/DrawableContainer;" || type == "Landroid/graphics/drawable/ColorDrawable;" || type == "Landroid/graphics/drawable/GradientDrawable;") {
        parents.emplace_back("Landroid/graphics/drawable/Drawable;");
    } else if (type == "Lcom/github/catvod/net/OkDns;" || type == "Lokhttp3/dnsoverhttps/DnsOverHttps;") {
        parents.emplace_back("Lokhttp3/Dns;");
    } else if (type == "Ljava/lang/ThreadLocal$SuppliedThreadLocal;" || type == "Ljava/lang/InheritableThreadLocal;") {
        parents.emplace_back("Ljava/lang/ThreadLocal;");
    } else if (type == "Ljava/lang/Class;") {
        parents.emplace_back("Ljava/io/Serializable;");
        parents.emplace_back("Ljava/lang/reflect/GenericDeclaration;");
        parents.emplace_back("Ljava/lang/reflect/Type;");
        parents.emplace_back("Ljava/lang/invoke/TypeDescriptor$OfField;");
        parents.emplace_back("Ljava/lang/constant/Constable;");
    } else if (type == "Ljava/lang/reflect/GenericDeclaration;") {
        parents.emplace_back("Ljava/lang/reflect/AnnotatedElement;");
    } else if (type == "Ljava/lang/reflect/ParameterizedType;" || type == "Ljava/lang/reflect/GenericArrayType;" ||
               type == "Ljava/lang/reflect/WildcardType;" ||
               type == "Ljava/lang/reflect/TypeVariable;") {
        parents.emplace_back("Ljava/lang/reflect/Type;");
    } else if (type == "Ljava/lang/invoke/TypeDescriptor$OfField;") {
        parents.emplace_back("Ljava/lang/invoke/TypeDescriptor;");
    } else if (type == "Ljava/lang/StringBuilder;" || type == "Ljava/lang/StringBuffer;") {
        parents.emplace_back("Ljava/lang/Appendable;");
        parents.emplace_back("Ljava/lang/CharSequence;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/lang/String;") {
        parents.emplace_back("Ljava/lang/CharSequence;");
        parents.emplace_back("Ljava/lang/Comparable;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/lang/ref/WeakReference;") {
        parents.emplace_back("Ljava/lang/ref/Reference;");
    } else if (type == "Ljava/util/ArrayDeque;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/Deque;");
        parents.emplace_back("Ljava/lang/Cloneable;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/concurrent/FutureTask;") {
        parents.emplace_back("Ljava/util/concurrent/RunnableFuture;");
    } else if (type == "Ljava/util/concurrent/RunnableFuture;") {
        parents.emplace_back("Ljava/lang/Runnable;");
        parents.emplace_back("Ljava/util/concurrent/Future;");
    } else if (type == "Ljava/util/concurrent/ScheduledFuture;") {
        parents.emplace_back("Ljava/util/concurrent/Future;");
        parents.emplace_back("Ljava/util/concurrent/Delayed;");
    } else if (type == "Ljava/util/concurrent/ThreadPoolExecutor;") {
        parents.emplace_back("Ljava/util/concurrent/AbstractExecutorService;");
    } else if (type == "Ljava/util/concurrent/AbstractExecutorService;" || type == "Ljava/util/concurrent/ScheduledExecutorService;") {
        parents.emplace_back("Ljava/util/concurrent/ExecutorService;");
    } else if (type == "Ljava/util/concurrent/ExecutorService;") {
        parents.emplace_back("Ljava/util/concurrent/Executor;");
    } else if (type == "Ljava/util/concurrent/Executors$DefaultThreadFactory;") {
        parents.emplace_back("Ljava/util/concurrent/ThreadFactory;");
    } else if (type == "Ljava/util/concurrent/ThreadPoolExecutor$CallerRunsPolicy;" ||
               type == "Ljava/util/concurrent/ThreadPoolExecutor$AbortPolicy;" ||
               type == "Ljava/util/concurrent/ThreadPoolExecutor$DiscardPolicy;") {
        parents.emplace_back("Ljava/util/concurrent/RejectedExecutionHandler;");
    } else if (type == "Ljava/util/concurrent/LinkedBlockingQueue;" || type == "Ljava/util/concurrent/SynchronousQueue;") {
        parents.emplace_back("Ljava/util/AbstractQueue;");
        parents.emplace_back("Ljava/util/concurrent/BlockingQueue;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/AbstractQueue;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/Queue;");
    } else if (type == "Ljava/util/concurrent/BlockingQueue;") {
        parents.emplace_back("Ljava/util/Queue;");
    } else if (type == "Ljava/util/Deque;") {
        parents.emplace_back("Ljava/util/Queue;");
    } else if (type == "Ljava/util/Collections$UnmodifiableList;") {
        parents.emplace_back("Ljava/util/List;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Collections$UnmodifiableSet;") {
        parents.emplace_back("Ljava/util/Set;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Collections$UnmodifiableCollection;") {
        parents.emplace_back("Ljava/util/Collection;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Collections$UnmodifiableCollection$1;") {
        parents.emplace_back("Ljava/util/Iterator;");
    } else if (type == "Ljava/util/Collections$UnmodifiableMap$UnmodifiableEntrySet$UnmodifiableEntry;") {
        parents.emplace_back("Ljava/util/Map$Entry;");
    } else if (type == "Ljava/util/Collections$SynchronizedMap;" ||
               type == "Ljava/util/Collections$UnmodifiableMap;") {
        parents.emplace_back("Ljava/util/Map;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/Collections$EmptyMap;") {
        parents.emplace_back("Ljava/util/AbstractMap;");
        parents.emplace_back("Ljava/util/Map;");
    } else if (type == "Ljava/util/Properties;") {
        parents.emplace_back("Ljava/util/Hashtable;");
    } else if (type == "Ljava/util/Hashtable;") {
        parents.emplace_back("Ljava/util/Map;");
        parents.emplace_back("Ljava/util/Dictionary;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/HashMap;") {
        parents.emplace_back("Ljava/util/AbstractMap;");
    } else if (type == "Ljava/util/AbstractMap;") {
        parents.emplace_back("Ljava/util/Map;");
        parents.emplace_back("Ljava/io/Serializable;");
    } else if (type == "Ljava/util/concurrent/CopyOnWriteArrayList$COWIterator;") {
        parents.emplace_back("Ljava/util/Iterator;");
    } else if (type == "Ljava/util/concurrent/CopyOnWriteArrayList;") {
        parents.emplace_back("Ljava/util/List;");
        parents.emplace_back("Ljava/util/RandomAccess;");
        parents.emplace_back("Ljava/io/Serializable;");
        parents.emplace_back("Ljava/lang/Cloneable;");
    } else if (type == "Ljava/util/ArrayList;" || type == "Ljava/util/Arrays$ArrayList;" ||
        type == "Ljava/util/Vector;" || type == "Ljava/util/AbstractSequentialList;") {
        parents.emplace_back("Ljava/util/AbstractList;");
    } else if (type == "Ljava/util/LinkedList;") {
        parents.emplace_back("Ljava/util/AbstractSequentialList;");
        parents.emplace_back("Ljava/util/Deque;");
    } else if (type == "Ljava/util/Stack;") {
        parents.emplace_back("Ljava/util/Vector;");
    } else if (type == "Ljava/util/HashSet;" || type == "Ljava/util/TreeSet;") {
        parents.emplace_back("Ljava/util/AbstractSet;");
    } else if (type == "Ljava/util/LinkedHashSet;") {
        parents.emplace_back("Ljava/util/HashSet;");
    } else if (type == "Ljava/util/AbstractList;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/List;");
    } else if (type == "Ljava/util/AbstractSet;") {
        parents.emplace_back("Ljava/util/AbstractCollection;");
        parents.emplace_back("Ljava/util/Set;");
    } else if (type == "Ljava/util/AbstractCollection;" || type == "Ljava/util/List;" ||
               type == "Ljava/util/Set;" || type == "Ljava/util/Queue;") {
        parents.emplace_back("Ljava/util/Collection;");
    } else if (type == "Ljava/util/Collection;") {
        parents.emplace_back("Ljava/lang/Iterable;");
    } else if (type == "Lokhttp3/FormBody;" || type == "Lokhttp3/MultipartBody;") {
        parents.emplace_back("Lokhttp3/RequestBody;");
    }
}

} // namespace

bool DexBundle::load(const std::string& jar_path, std::string& error) {
    constructor_forwarders_.clear();
    expanded_payload_ = false;
    entries_.clear();
    class_names_.clear();
    class_entries_.clear();
    guard_config_.reset();
    archive_.reset();
    image_.reset();
    error.clear();

    JarReader reader;
    if (!reader.openFile(jar_path)) {
        error = reader.lastError();
        return false;
    }
    JarReader companion;
    const auto directory = fsutil::joinPath(fsutil::parentPath(jar_path), "payload-dex");
    if (fsutil::isDirectory(directory)) {
        const auto path = fsutil::joinPath(directory, reader.sha256() + ".jar");
        if (fsutil::exists(path) && !companion.openFile(path)) {
            error = "Spider payload: " + companion.lastError();
            return false;
        }
    }
    if (!loadArchives(reader, companion.isOpen() ? &companion : nullptr, error)) return false;
    attachArchive(std::move(reader));
    return true;
}

std::vector<std::string> DexBundle::arm64Libraries() const {
    std::vector<std::string> primary;
    std::vector<std::string> root;
    std::vector<std::string> other;
    std::lock_guard<std::mutex> lock(archive_mutex_);
    if (!archive_) return primary;
    // 不同壳把 AArch64 桥库放在不同位置：APK 布局是 lib/arm64-v8a/*.so，加固壳常把
    // 桥库平铺在 JAR 根目录或 assets/ 下。先尝试标准位置，再退回根目录，最后其他位置；
    // 明确属于其他 ABI 的目录不参与，避免把 armeabi-v7a 的库当 AArch64 执行。
    static const char* const kOtherAbis[] = {"/armeabi-v7a/", "/armeabi/", "/x86_64/", "/x86/",
                                             "/mips64/", "/mips/", "/riscv64/", "/riscv32/"};
    for (const auto& entry : archive_->entries()) {
        const auto& name = entry.name;
        if (name.size() <= 3 || name.compare(name.size() - 3, 3, ".so") != 0) continue;
        if (entry.uncompressed_size <= 4 || entry.uncompressed_size > (64u << 20)) continue;
        bool foreign = false;
        for (const auto* abi : kOtherAbis)
            if (name.find(abi) != std::string::npos) { foreign = true; break; }
        if (foreign) continue;
        if (name.find("/arm64-v8a/") != std::string::npos) {
            primary.push_back(name);
        } else if (name.find('/') == std::string::npos) {
            root.push_back(name);
        } else {
            other.push_back(name);
        }
    }
    primary.insert(primary.end(), root.begin(), root.end());
    primary.insert(primary.end(), other.begin(), other.end());
    // Guest ABI 是 arm64-v8a（android.os.Build.CPU_ABI）。壳里同时带 v7/v8 两份桥库时，
    // 名称含 "v8"/"arm64" 的优先，避免先用 32 位库浪费一轮执行再回退。
    const auto abi_rank = [](const std::string& name) {
        const auto base = name.substr(name.rfind('/') == std::string::npos ? 0 : name.rfind('/') + 1);
        const auto lower = str::toLower(base);
        if (lower.find("v8") != std::string::npos || lower.find("arm64") != std::string::npos) return 0;
        if (lower.find("v7") != std::string::npos || lower.find("arm") != std::string::npos) return 2;
        return 1;
    };
    const size_t primary_end = static_cast<size_t>([&] {
        size_t n = 0;
        for (const auto& name : primary) if (name.find("/arm64-v8a/") != std::string::npos) ++n;
        return n;
    }());
    std::stable_sort(primary.begin() + static_cast<std::ptrdiff_t>(primary_end), primary.end(),
                     [&](const std::string& a, const std::string& b) { return abi_rank(a) < abi_rank(b); });
    return primary;
}

bool DexBundle::hasResource(const std::string& name) const {
    std::lock_guard<std::mutex> lock(archive_mutex_);
    return archive_ && archive_->contains(name);
}

bool DexBundle::readResource(const std::string& name, std::vector<uint8_t>& bytes) const {
    std::lock_guard<std::mutex> lock(archive_mutex_);
    const auto* entry = archive_ ? archive_->find(name) : nullptr;
    return entry && archive_->extract(*entry, bytes);
}

std::shared_ptr<const Arm64Elf> DexBundle::arm64Image(const std::string& name) const {
    std::lock_guard<std::mutex> lock(archive_mutex_);
    if (image_ && image_name_ == name) return image_;
    const auto* entry = archive_ ? archive_->find(name) : nullptr;
    std::vector<uint8_t> bytes;
    if (!entry || entry->uncompressed_size > (64u << 20) || !archive_->extract(*entry, bytes)) return {};
    const bool cacheable = bytes.size() <= (4u << 20);
    auto image = std::make_shared<const Arm64Elf>(std::move(bytes));
    // Retain at most one parsed module per JAR. Cpu owns all writable state.
    if (cacheable) {
        image_name_ = name;
        image_ = image;
    }
    return image;
}

void DexBundle::attachArchive(JarReader&& reader) {
    image_.reset();
    constructor_forwarders_.clear();
    loadGuardConfig(reader);
    archive_ = std::make_shared<JarReader>(std::move(reader));
}

void DexBundle::loadGuardConfig(const JarReader& reader) {
    if (const auto* asset = reader.find("assets/ftyguard_v8.so"); asset &&
        asset->uncompressed_size <= (4u << 20) && asset->compressed_size <= (4u << 20)) {
        std::vector<uint8_t> library;
        if (reader.extract(*asset, library)) guard_config_ = GuardConfig::fromArm64Library(library);
        TVBOX_LOGD("loader", "Guard configuration codec %s", guard_config_ ? "available" : "unrecognized");
    }

}

bool DexBundle::loadArchives(const JarReader& reader, const JarReader* companion, std::string& error) {
    if (!appendJar(reader, "", error)) return false;
    if (companion) {
        if (appendJar(*companion, "payload/", error)) return true;
        error = "Spider payload: " + error;
        return false;
    }

    for (const auto& asset : reader.entries()) {
        constexpr std::string_view prefix = "assets/";
        constexpr std::string_view suffix = ".guard";
        const std::string_view name = asset.name;
        if (name.size() <= prefix.size() + suffix.size() ||
            name.substr(0, prefix.size()) != prefix || name.substr(name.size() - suffix.size()) != suffix ||
            asset.uncompressed_size > kMaxEmbeddedDexArchiveSize ||
            asset.compressed_size > kMaxEmbeddedDexArchiveSize) continue;

        std::vector<uint8_t> bytes;
        if (!reader.extract(asset, bytes)) continue;
        const GuardDecoder decode = hasGuardArchiveFooter(bytes, decodeGuardByte) ? decodeGuardByte :
            name == kRotatedGuardAsset && hasGuardArchiveFooter(bytes, decodeRotatedGuardByte) ?
                decodeRotatedGuardByte : nullptr;
        if (!decode) continue;
        std::transform(bytes.begin(), bytes.end(), bytes.begin(), decode);

        JarReader embedded;
        if (!embedded.openMemory(std::move(bytes))) {
            error = asset.name + ": " + embedded.lastError();
            return false;
        }
        std::string payload_error;
        if (!appendJar(embedded, "payload/", payload_error)) {
            error = asset.name + ": " + payload_error;
            return false;
        }
        TVBOX_LOGD("loader", "从原始 JAR 载入 Spider 载荷：%s", asset.name.c_str());
        return true;
    }
#ifdef TVBOX_ARM64_JNI
    return expandArm64Payload(reader, error);
#else
    // A bundled .so alone does not mean this Spider needs native code.
    // Leave unsupported native calls to the interpreter's linkage checks.
    return true;
#endif
}

#ifdef TVBOX_ARM64_JNI
// 加固壳（嗷呜/Amns 系）把内层 Spider 实现放在一个 ARM64 桥库里：
// 库只导出 JNI_OnLoad，通过 RegisterNatives 注册 getLoader(InputStream)，
// 由它把随包携带的加密码流解密成内层 DEX 容器。
// 该容器在本机通过 arm64_loader_io 的虚拟 VFS 产出，再按 payload/ 前缀并入同一
// bundle；这样 Init.init 里 getLoader 返回的类加载器就能找到内层站点类。
bool DexBundle::expandArm64Payload(const JarReader& reader, std::string& error) {
    error.clear();
    const auto libraries = arm64Libraries();
    if (libraries.empty()) return true;

    // 输入候选：随包携带的二进制资源（常见扩展名），排除已识别的 .guard 载荷。
    static const char* const kInputSuffixes[] = {".amns", ".bin", ".dat", ".pak"};
    for (const auto& library : libraries) {
        std::vector<uint8_t> elf;
        if (!readResource(library, elf)) continue;
        for (const auto& asset : reader.entries()) {
            const std::string_view name = asset.name;
            bool candidate = false;
            for (const auto* suffix : kInputSuffixes) {
                const std::string_view tail(suffix);
                if (name.size() > tail.size() && name.compare(name.size() - tail.size(), tail.size(), tail) == 0) {
                    candidate = true;
                    break;
                }
            }
            if (!candidate) continue;
            if (asset.uncompressed_size <= 1024 || asset.uncompressed_size > kMaxEmbeddedDexArchiveSize) continue;

            std::vector<uint8_t> input;
            if (!reader.extract(asset, input)) continue;
            Arm64LoaderIO options{package_name_, "/data/local/tmp", 8192};
            Arm64LoaderResult result;
            try {
                result = runArm64LoaderIO(elf, input, options);
            } catch (const std::exception& failure) {
                TVBOX_LOGD("loader", "ARM64 载荷展开跳过 %s + %s：%s", library.c_str(),
                           asset.name.c_str(), failure.what());
                continue;
            }
            if (result.archive.empty()) {
                TVBOX_LOGD("loader", "ARM64 载荷 %s + %s 未产生容器（reads=%zu lookup=%s）",
                           library.c_str(), asset.name.c_str(), result.reads,
                           result.requested_class.c_str());
                continue;
            }
            JarReader embedded;
            if (!embedded.openMemory(std::move(result.archive))) {
                error = asset.name + ": " + embedded.lastError();
                return false;
            }
            std::string payload_error;
            if (!appendJar(embedded, "payload/", payload_error)) {
                TVBOX_LOGD("loader", "ARM64 载荷 %s + %s 容器不含 DEX：%s", library.c_str(),
                           asset.name.c_str(), payload_error.c_str());
                continue;
            }
            expanded_payload_ = true;
            TVBOX_LOGD("loader",
                       "ARM64 载荷展开完成 %s + %s：注册 %zu 项，读取 %zu 字节，内层目标类 %s",
                       library.c_str(), asset.name.c_str(), result.registered_methods,
                       result.bytes_read, result.requested_class.c_str());
            return true;
        }
    }
    return true;
}

#endif

bool DexBundle::appendJar(const JarReader& reader, const std::string& entry_prefix, std::string& error) {
    const auto names = reader.dexNames();
    if (names.empty()) {
        error = "JAR 中不含 classes.dex";
        return false;
    }

    const size_t initial_size = entries_.size();
    for (const auto& name : names) {
        const auto entry = entry_prefix + name;
        std::vector<uint8_t> bytes;
        auto dex = std::make_unique<DexFile>();
        if (!reader.extract(name, bytes) || !dex->loadFromMemory(std::move(bytes))) {
            const auto& reason = dex->lastError().empty() ? reader.lastError() : dex->lastError();
            if (error.empty()) error = entry + ": " + reason;
            TVBOX_LOGW("loader", "跳过 %s：%s", entry.c_str(), reason.c_str());
            continue;
        }
        addDex(entry, std::move(dex));
    }
    return entries_.size() != initial_size;
}

void DexBundle::addDex(std::string name, std::unique_ptr<DexFile> dex) {
    for (const auto& class_name : dex->getClassNames()) {
        if (class_entries_.emplace(class_name, entries_.size()).second) {
            class_names_.push_back(class_name);
        } else {
            TVBOX_LOGD("loader", "重复类 %s，保留前序 DEX 定义", class_name.c_str());
        }
    }
    entries_.push_back({std::move(name), std::move(dex)});
}

const DexFile* DexBundle::findDex(const std::string& class_name) const {
    const auto found = class_entries_.find(class_name);
    return found == class_entries_.end() ? nullptr : entries_[found->second].dex.get();
}

const ClassInfo* DexBundle::findClass(const std::string& class_name) const {
    const DexFile* dex = findDex(class_name);
    return dex == nullptr ? nullptr : dex->findClass(class_name);
}

const std::string& DexBundle::entryName(const DexFile& dex) const {
    for (const auto& entry : entries_) {
        if (entry.dex.get() == &dex) return entry.name;
    }
    static const std::string unknown = "DEX";
    return unknown;
}

ResolvedMethod DexBundle::declaredMethod(const std::string& class_name, const std::string& name,
                                    const std::string& descriptor) const {
    const DexFile* dex = findDex(class_name);
    if (dex == nullptr) return {};
    const uint32_t index = dex->findMethod(class_name, name, descriptor);
    if (index == NO_INDEX) return {};
    return {dex, dex->getMethod(index)};
}

ResolvedMethod DexBundle::payloadMethod(const std::string& class_name, const std::string& name,
                                        const std::string& descriptor) const {
    for (const auto& entry : entries_) {
        if (entry.name.compare(0, 8, "payload/") != 0 || !entry.dex->findClass(class_name)) continue;
        const auto index = entry.dex->findMethod(class_name, name, descriptor);
        if (index == NO_INDEX) return {};
        return {entry.dex.get(), entry.dex->getMethod(index)};
    }
    return {};
}

ResolvedMethod DexBundle::findMethod(const std::string& class_name, const std::string& name,
                                const std::string& descriptor) const {
    std::vector<std::string> interfaces;
    std::unordered_set<std::string> visited;
    std::string current = class_name;
    while (!current.empty() && visited.insert(current).second) {
        if (auto method = declaredMethod(current, name, descriptor)) return method;
        const auto* info = findClass(current);
        if (info == nullptr) break;
        interfaces.insert(interfaces.end(), info->interfaces.begin(), info->interfaces.end());
        current = info->super_name;
    }
    while (!interfaces.empty()) {
        std::string interface = std::move(interfaces.back());
        interfaces.pop_back();
        if (!visited.insert(interface).second) continue;
        if (auto method = declaredMethod(interface, name, descriptor); method && method.method->hasCode()) return method;
        const auto* info = findClass(interface);
        if (info != nullptr) interfaces.insert(interfaces.end(), info->interfaces.begin(), info->interfaces.end());
    }
    return {};
}

std::vector<std::string> DexBundle::superTypes(const std::string& type) const {
    std::vector<std::string> parents;
    if (const auto* info = findClass(type)) {
        parents = info->interfaces;
        if (!info->super_name.empty()) parents.push_back(info->super_name);
        // 部分内置父类的语义（如 ArrayList→AbstractList）也适用于 DEX 中声明的类，
        // 补上内置映射避免在混合层次上丢失方法。
        appendBuiltinParents(type, parents);
        return parents;
    }
    appendBuiltinParents(type, parents);
    return parents;
}

bool DexBundle::isAssignable(const std::string& actual, const std::string& target) const {
    if (actual.empty() || target.empty()) return false;
    if (actual == target || target == "Ljava/lang/Object;") return true;

    std::unordered_set<std::string> visited;
    std::vector<std::string> pending{actual};
    while (!pending.empty()) {
        std::string current = std::move(pending.back());
        pending.pop_back();
        if (current == target) return true;
        if (!visited.insert(current).second) continue;
        const auto* info = findClass(current);
        if (info == nullptr) {
            if (current == "Landroid/app/Application;") pending.push_back("Landroid/content/Context;");
            if (current == "Ldalvik/system/DexClassLoader;") pending.push_back("Ljava/lang/ClassLoader;");
            appendBuiltinParents(current, pending);
            if (current == "Ljava/util/LinkedHashMap;") pending.push_back("Ljava/util/HashMap;");
            continue;
        }
        pending.insert(pending.end(), info->interfaces.begin(), info->interfaces.end());
        if (!info->super_name.empty()) pending.push_back(info->super_name);
    }
    return false;
}

std::string DexBundle::fieldOwner(const std::string& class_name, const std::string& name,
                                  const std::string& type, bool is_static) const {
    std::unordered_set<std::string> visited;
    std::vector<std::string> pending{class_name};
    while (!pending.empty()) {
        std::string current = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        const auto* info = findClass(current);
        if (info == nullptr) continue;
        const auto& fields = is_static ? info->static_fields : info->instance_fields;
        for (const auto& field : fields) {
            if (field.name == name && field.type == type) return current;
        }
        if (!info->super_name.empty()) pending.push_back(info->super_name);
        if (is_static) pending.insert(pending.end(), info->interfaces.rbegin(), info->interfaces.rend());
    }
    return {};
}

} // namespace tvbox
