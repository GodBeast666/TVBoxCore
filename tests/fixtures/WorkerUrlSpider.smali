.class public final Lcom/github/catvod/spider/WorkerUrlSpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;

.field private url:Ljava/lang/String;
.field private code:I
.field private first:Lcom/github/catvod/spider/WorkerUrlSpider;
.field private second:Lcom/github/catvod/spider/WorkerUrlSpider;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method private static launch(Ljava/lang/String;Ljava/lang/String;)Lcom/github/catvod/spider/WorkerUrlSpider;
    .registers 5
    new-instance v0, Lcom/github/catvod/spider/WorkerUrlSpider;
    invoke-direct {v0}, Lcom/github/catvod/spider/WorkerUrlSpider;-><init>()V
    invoke-virtual {p0, p1}, Ljava/lang/String;->concat(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    iput-object v1, v0, Lcom/github/catvod/spider/WorkerUrlSpider;->url:Ljava/lang/String;
    new-instance v2, Ljava/lang/Thread;
    invoke-direct {v2, v0}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v2}, Ljava/lang/Thread;->start()V
    return-object v0
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 5
    const-string v0, "/first"
    invoke-static {p2, v0}, Lcom/github/catvod/spider/WorkerUrlSpider;->launch(Ljava/lang/String;Ljava/lang/String;)Lcom/github/catvod/spider/WorkerUrlSpider;
    move-result-object v1
    iput-object v1, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->first:Lcom/github/catvod/spider/WorkerUrlSpider;
    const-string v0, "/second"
    invoke-static {p2, v0}, Lcom/github/catvod/spider/WorkerUrlSpider;->launch(Ljava/lang/String;Ljava/lang/String;)Lcom/github/catvod/spider/WorkerUrlSpider;
    move-result-object v1
    iput-object v1, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->second:Lcom/github/catvod/spider/WorkerUrlSpider;
    return-void
.end method

.method public run()V
    .registers 4
    iget-object v0, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->url:Ljava/lang/String;
    new-instance v1, Ljava/net/URL;
    invoke-direct {v1, v0}, Ljava/net/URL;-><init>(Ljava/lang/String;)V
    invoke-virtual {v1}, Ljava/net/URL;->openStream()Ljava/io/InputStream;
    move-result-object v2
    invoke-virtual {v2}, Ljava/io/InputStream;->read()I
    move-result v0
    iput v0, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->code:I
    invoke-virtual {v2}, Ljava/io/InputStream;->close()V
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 5
    const/16 v2, 65
    iget-object v0, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->first:Lcom/github/catvod/spider/WorkerUrlSpider;
    iget v0, v0, Lcom/github/catvod/spider/WorkerUrlSpider;->code:I
    if-ne v0, v2, :missing
    iget-object v0, p0, Lcom/github/catvod/spider/WorkerUrlSpider;->second:Lcom/github/catvod/spider/WorkerUrlSpider;
    iget v0, v0, Lcom/github/catvod/spider/WorkerUrlSpider;->code:I
    if-ne v0, v2, :missing
    const-string v0, "{\"complete\":true}"
    return-object v0
    :missing
    const-string v0, "{\"complete\":false}"
    return-object v0
.end method
