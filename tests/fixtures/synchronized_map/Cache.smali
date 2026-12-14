.class final Lcom/github/catvod/spider/SyncMapProbe$Cache;
.super Ljava/util/LinkedHashMap;

.method constructor <init>()V
    .registers 4
    const v0, 0x4
    const v1, 0x3f400000
    const v2, 0x1
    invoke-direct {p0, v0, v1, v2}, Ljava/util/LinkedHashMap;-><init>(IFZ)V
    return-void
.end method

.method public get(Ljava/lang/Object;)Ljava/lang/Object;
    .registers 3
    const-string v0, "override"
    invoke-virtual {v0, p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :ordinary
    const-string v0, "dispatched"
    return-object v0
  :ordinary
    invoke-super {p0, p1}, Ljava/util/LinkedHashMap;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v0
    return-object v0
.end method

.method protected removeEldestEntry(Ljava/util/Map$Entry;)Z
    .registers 4
    invoke-virtual {p0}, Ljava/util/AbstractMap;->size()I
    move-result v0
    const/4 v1, 0x2
    if-le v0, v1, :keep
    const/4 v0, 0x1
    return v0
  :keep
    const/4 v0, 0x0
    return v0
.end method
