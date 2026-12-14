.class public final Lcom/github/catvod/spider/CompletionDrainSpider;
.super Ljava/lang/Object;
.implements Ljava/util/concurrent/Callable;

.field private url:Ljava/lang/String;
.field private winner:Ljava/lang/String;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method private static submit(Ljava/util/concurrent/ExecutorCompletionService;Ljava/lang/String;Ljava/lang/String;)V
    .registers 5
    new-instance v0, Lcom/github/catvod/spider/CompletionDrainSpider;
    invoke-direct {v0}, Lcom/github/catvod/spider/CompletionDrainSpider;-><init>()V
    invoke-virtual {p1, p2}, Ljava/lang/String;->concat(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    iput-object v1, v0, Lcom/github/catvod/spider/CompletionDrainSpider;->url:Ljava/lang/String;
    invoke-virtual {p0, v0}, Ljava/util/concurrent/ExecutorCompletionService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 6
    const/4 v0, 2
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, Ljava/util/concurrent/ExecutorCompletionService;
    invoke-direct {v1, v0}, Ljava/util/concurrent/ExecutorCompletionService;-><init>(Ljava/util/concurrent/Executor;)V
    const-string v2, "/slow"
    invoke-static {v1, p2, v2}, Lcom/github/catvod/spider/CompletionDrainSpider;->submit(Ljava/util/concurrent/ExecutorCompletionService;Ljava/lang/String;Ljava/lang/String;)V
    const-string v2, "/fast"
    invoke-static {v1, p2, v2}, Lcom/github/catvod/spider/CompletionDrainSpider;->submit(Ljava/util/concurrent/ExecutorCompletionService;Ljava/lang/String;Ljava/lang/String;)V
    const-string v2, "/unconsumed"
    invoke-virtual {p2, v2}, Ljava/lang/String;->endsWith(Ljava/lang/String;)Z
    move-result v2
    if-nez v2, :exit
    invoke-virtual {v1}, Ljava/util/concurrent/ExecutorCompletionService;->take()Ljava/util/concurrent/Future;
    move-result-object v0
    invoke-interface {v0}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v0
    check-cast v0, Ljava/lang/String;
    iput-object v0, p0, Lcom/github/catvod/spider/CompletionDrainSpider;->winner:Ljava/lang/String;
    :exit
    return-void
.end method

.method public call()Ljava/lang/Object;
    .registers 4
    iget-object v0, p0, Lcom/github/catvod/spider/CompletionDrainSpider;->url:Ljava/lang/String;
    new-instance v1, Ljava/net/URL;
    invoke-direct {v1, v0}, Ljava/net/URL;-><init>(Ljava/lang/String;)V
    invoke-virtual {v1}, Ljava/net/URL;->openStream()Ljava/io/InputStream;
    move-result-object v2
    invoke-virtual {v2}, Ljava/io/InputStream;->read()I
    move-result v0
    invoke-virtual {v2}, Ljava/io/InputStream;->close()V
    const/16 v1, 65
    if-ne v0, v1, :other
    const-string v0, "{\"winner\":true}"
    return-object v0
    :other
    const-string v0, "{\"winner\":false}"
    return-object v0
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 3
    iget-object v0, p0, Lcom/github/catvod/spider/CompletionDrainSpider;->winner:Ljava/lang/String;
    return-object v0
.end method
