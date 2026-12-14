.class public final Lcom/github/catvod/spider/CallTransportSpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;

.field private endpoint:Ljava/lang/String;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 3
    iput-object p2, p0, Lcom/github/catvod/spider/CallTransportSpider;->endpoint:Ljava/lang/String;
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 3
    const-string v0, "{}"
    return-object v0
.end method

.method private fetch()V
    .registers 3
    iget-object v0, p0, Lcom/github/catvod/spider/CallTransportSpider;->endpoint:Ljava/lang/String;
    new-instance v1, Ljava/net/URL;
    invoke-direct {v1,v0}, Ljava/net/URL;-><init>(Ljava/lang/String;)V
    invoke-virtual {v1}, Ljava/net/URL;->openStream()Ljava/io/InputStream;
    move-result-object v0
    invoke-virtual {v0}, Ljava/io/InputStream;->close()V
    return-void
.end method

.method public run()V
    .registers 2
    :start
    invoke-direct {p0}, Lcom/github/catvod/spider/CallTransportSpider;->fetch()V
    :end
    return-void
    .catch Ljava/io/IOException; {:start .. :end} :caught
    :caught
    move-exception v0
    return-void
.end method

.method public detailContent(Ljava/util/List;)Ljava/lang/String;
    .registers 3
    invoke-direct {p0}, Lcom/github/catvod/spider/CallTransportSpider;->fetch()V
    const-string v0, ""
    return-object v0
.end method

.method public playerContent(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;
    .registers 7
    const-string v0, "clean"
    invoke-virtual {v0,p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-nez v1, :empty
    const-string v0, "thread"
    invoke-virtual {v0,p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-eqz v1, :pool
    new-instance v0, Ljava/lang/Thread;
    invoke-direct {v0,p0}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v0}, Ljava/lang/Thread;->start()V
    invoke-virtual {v0}, Ljava/lang/Thread;->join()V
    goto :empty
    :pool
    const-string v0, "pool"
    invoke-virtual {v0,p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-eqz v1, :direct
    const/4 v0, 0x1
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    invoke-interface {v0,p0}, Ljava/util/concurrent/ExecutorService;->submit(Ljava/lang/Runnable;)Ljava/util/concurrent/Future;
    move-result-object v1
    invoke-interface {v1}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    goto :empty
    :direct
    invoke-virtual {p0}, Lcom/github/catvod/spider/CallTransportSpider;->run()V
    const-string v0, "success"
    invoke-virtual {v0,p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-eqz v1, :empty
    const-string v0, "{\"list\":[]}"
    return-object v0
    :empty
    const-string v0, ""
    return-object v0
.end method
