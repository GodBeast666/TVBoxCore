.class public final Lcom/github/catvod/spider/SyncMapProbe$Key;
.super Ljava/lang/Object;

.field private final parts:[Ljava/lang/Object;

.method public constructor <init>([Ljava/lang/Object;)V
    .registers 2
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    invoke-virtual {p1}, [Ljava/lang/Object;->clone()Ljava/lang/Object;
    move-result-object p1
    check-cast p1, [Ljava/lang/Object;
    iput-object p1, p0, Lcom/github/catvod/spider/SyncMapProbe$Key;->parts:[Ljava/lang/Object;
    return-void
.end method

.method public hashCode()I
    .registers 2
    iget-object v0, p0, Lcom/github/catvod/spider/SyncMapProbe$Key;->parts:[Ljava/lang/Object;
    invoke-static {v0}, Ljava/util/Arrays;->hashCode([Ljava/lang/Object;)I
    move-result v0
    return v0
.end method

.method public equals(Ljava/lang/Object;)Z
    .registers 3
    instance-of v0, p1, Lcom/github/catvod/spider/SyncMapProbe$Key;
    if-eqz v0, :done
    check-cast p1, Lcom/github/catvod/spider/SyncMapProbe$Key;
    iget-object v0, p0, Lcom/github/catvod/spider/SyncMapProbe$Key;->parts:[Ljava/lang/Object;
    iget-object p1, p1, Lcom/github/catvod/spider/SyncMapProbe$Key;->parts:[Ljava/lang/Object;
    invoke-static {v0, p1}, Ljava/util/Arrays;->equals([Ljava/lang/Object;[Ljava/lang/Object;)Z
    move-result v0
  :done
    return v0
.end method
