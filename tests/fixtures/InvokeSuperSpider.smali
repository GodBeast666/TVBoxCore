.class public final Lcom/github/catvod/spider/InvokeSuperSpider;
.super Lcom/github/catvod/crawler/Spider;

.field private initialized:Z

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Lcom/github/catvod/crawler/Spider;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 3
    invoke-super {p0, p1, p2}, Lcom/github/catvod/spider/InvokeSuperSpider;->init(Landroid/content/Context;Ljava/lang/String;)V
    return-void
.end method

.method public init(Landroid/content/Context;)V
    .registers 3
    const/4 v0, 0x1
    iput-boolean v0, p0, Lcom/github/catvod/spider/InvokeSuperSpider;->initialized:Z
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 3
    iget-boolean v0, p0, Lcom/github/catvod/spider/InvokeSuperSpider;->initialized:Z
    if-eqz v0, :missing
    const-string v0, "{\"initialized\":true}"
    return-object v0
    :missing
    const-string v0, "{\"initialized\":false}"
    return-object v0
.end method
