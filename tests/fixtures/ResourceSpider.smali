.class public final Lcom/github/catvod/spider/ResourceSpider;
.super Ljava/lang/Object;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 3
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 7
    const-string v0, "missing.class"
    invoke-static {v0}, Ljava/lang/ClassLoader;->getSystemResources(Ljava/lang/String;)Ljava/util/Enumeration;
    move-result-object v1
    if-eqz v1, :fail
    invoke-interface {v1}, Ljava/util/Enumeration;->hasMoreElements()Z
    move-result v2
    if-nez v2, :fail
    :empty_start
    invoke-interface {v1}, Ljava/util/Enumeration;->nextElement()Ljava/lang/Object;
    :empty_end
    goto :fail
    .catch Ljava/util/NoSuchElementException; {:empty_start .. :empty_end} :empty
    :empty
    move-exception v2
    const-class v0, Lcom/github/catvod/spider/ResourceSpider;
    invoke-virtual {v0}, Ljava/lang/Class;->getClassLoader()Ljava/lang/ClassLoader;
    move-result-object v0
    const-string v2, "assets/test.txt"
    invoke-virtual {v0,v2}, Ljava/lang/ClassLoader;->getResources(Ljava/lang/String;)Ljava/util/Enumeration;
    move-result-object v1
    invoke-interface {v1}, Ljava/util/Enumeration;->hasMoreElements()Z
    move-result v3
    if-eqz v3, :fail
    invoke-interface {v1}, Ljava/util/Enumeration;->nextElement()Ljava/lang/Object;
    move-result-object v3
    check-cast v3, Ljava/net/URL;
    invoke-virtual {v3}, Ljava/net/URL;->openStream()Ljava/io/InputStream;
    move-result-object v3
    invoke-virtual {v3}, Ljava/io/InputStream;->read()I
    move-result v3
    const/16 v4, 0x41
    if-ne v3, v4, :fail
    invoke-interface {v1}, Ljava/util/Enumeration;->hasMoreElements()Z
    move-result v3
    if-nez v3, :fail
    invoke-virtual {v0,v2}, Ljava/lang/ClassLoader;->getResourceAsStream(Ljava/lang/String;)Ljava/io/InputStream;
    move-result-object v3
    invoke-virtual {v3}, Ljava/io/InputStream;->read()I
    move-result v3
    if-ne v3, v4, :fail
    # A different call site with no linkage guard keeps the host fallback.
    :fallback_start
    invoke-static {}, Lfixture/MissingDependency;->getInstance()Ljava/lang/Object;
    move-result-object v3
    if-nez v3, :fail
    :fallback_end
    goto :missing_start
    .catch Ljava/lang/Exception; {:fallback_start .. :fallback_end} :unexpected
    :unexpected
    move-exception v3
    goto :fail
    :missing_start
    invoke-static {}, Lfixture/MissingDependency;->getInstance()Ljava/lang/Object;
    :missing_end
    goto :fail
    .catch Ljava/lang/NoClassDefFoundError; {:missing_start .. :missing_end} :missing
    :missing
    move-exception v0
    invoke-virtual {v0}, Ljava/lang/Throwable;->getMessage()Ljava/lang/String;
    move-result-object v1
    const-string v2, "fixture/MissingDependency"
    invoke-virtual {v1,v2}, Ljava/lang/String;->contains(Ljava/lang/CharSequence;)Z
    move-result v3
    if-eqz v3, :fail
    const-string v0, "{\"list\":[]}"
    return-object v0
    :fail
    const-string v0, "{}"
    return-object v0
.end method
