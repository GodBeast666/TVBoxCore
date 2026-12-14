.class public Lcom/github/catvod/spider/SyncMapProbe;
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

# Equal but distinct composite keys and unequal keys with the same Java String hash.
.method public static exerciseKeys()Z
    .registers 8
    new-instance v0, Ljava/util/HashMap;
    invoke-direct {v0}, Ljava/util/HashMap;-><init>()V
    const-string v1, "Aa"
    invoke-static {v1}, Lcom/github/catvod/spider/SyncMapProbe;->makeKey(Ljava/lang/String;)Ljava/lang/Object;
    move-result-object v2
    invoke-static {v1}, Lcom/github/catvod/spider/SyncMapProbe;->makeKey(Ljava/lang/String;)Ljava/lang/Object;
    move-result-object v3
    const-string v4, "BB"
    invoke-static {v4}, Lcom/github/catvod/spider/SyncMapProbe;->makeKey(Ljava/lang/String;)Ljava/lang/Object;
    move-result-object v5
    invoke-interface {v0, v2, v1}, Ljava/util/Map;->put(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    invoke-interface {v0, v5, v4}, Ljava/util/Map;->put(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    invoke-interface {v0, v3}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    if-ne v6, v1, :fail
    invoke-interface {v0, v5}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    if-ne v6, v4, :fail
    invoke-interface {v0, v3}, Ljava/util/Map;->remove(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    if-ne v6, v1, :fail
    invoke-interface {v0, v2}, Ljava/util/Map;->containsKey(Ljava/lang/Object;)Z
    move-result v6
    if-nez v6, :fail
    invoke-interface {v0}, Ljava/util/Map;->keySet()Ljava/util/Set;
    move-result-object v6
    invoke-interface {v6}, Ljava/util/Set;->iterator()Ljava/util/Iterator;
    move-result-object v6
    invoke-interface {v6}, Ljava/util/Iterator;->next()Ljava/lang/Object;
    move-result-object v7
    if-ne v7, v5, :fail
    const/4 v0, 0x1
    return v0
  :fail
    const/4 v0, 0x0
    return v0
.end method

.method private static makeKey(Ljava/lang/String;)Ljava/lang/Object;
    .registers 4
    const/4 v0, 0x0
    filled-new-array {p0, v0}, [Ljava/lang/Object;
    move-result-object v1
    new-instance v2, Lcom/github/catvod/spider/SyncMapProbe$Key;
    invoke-direct {v2, v1}, Lcom/github/catvod/spider/SyncMapProbe$Key;-><init>([Ljava/lang/Object;)V
    return-object v2
.end method

.method public static exercise()Ljava/lang/String;
    .registers 6
    new-instance v0, Lcom/github/catvod/spider/SyncMapProbe$Cache;
    invoke-direct {v0}, Lcom/github/catvod/spider/SyncMapProbe$Cache;-><init>()V
    invoke-static {v0}, Ljava/util/Collections;->synchronizedMap(Ljava/util/Map;)Ljava/util/Map;
    move-result-object v1
    const-string v2, "A"
    const-string v3, "B"
    const-string v4, "C"
    invoke-virtual {v0, v2, v2}, Ljava/util/LinkedHashMap;->put(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    invoke-interface {v1, v3, v3}, Ljava/util/Map;->put(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    monitor-enter v1
    :try_start
    invoke-interface {v1, v2}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v5
    :try_end
    monitor-exit v1
    .catchall {:try_start .. :try_end} :unlock
    invoke-virtual {v2, v5}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v5
    if-eqz v5, :fail
    invoke-interface {v1, v4, v4}, Ljava/util/Map;->put(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    invoke-interface {v1, v3}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v5
    if-nez v5, :fail
    invoke-interface {v1, v4}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v5
    invoke-virtual {v4, v5}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v5
    if-eqz v5, :fail
    const-string v2, "override"
    invoke-interface {v1, v2}, Ljava/util/Map;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v5
    const-string v3, "dispatched"
    invoke-virtual {v3, v5}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v5
    if-eqz v5, :fail
    invoke-interface {v1}, Ljava/util/Map;->size()I
    move-result v5
    const/4 v2, 0x2
    if-ne v2, v5, :fail
    invoke-static {}, Lcom/github/catvod/spider/SyncMapProbe;->exerciseKeys()Z
    move-result v5
    if-eqz v5, :fail
    const-string v0, "{\"result\":\"bounded and delegated\"}"
    return-object v0
  :fail
    const-string v0, "{\"result\":\"mismatch\"}"
    return-object v0
  :unlock
    move-exception v5
    monitor-exit v1
    throw v5
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 2
    invoke-static {}, Lcom/github/catvod/spider/SyncMapProbe;->exercise()Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method

.method public static main([Ljava/lang/String;)V
    .registers 2
    invoke-static {}, Lcom/github/catvod/spider/SyncMapProbe;->exercise()Ljava/lang/String;
    move-result-object v0
    sget-object v1, Ljava/lang/System;->out:Ljava/io/PrintStream;
    invoke-virtual {v1, v0}, Ljava/io/PrintStream;->println(Ljava/lang/String;)V
    return-void
.end method
