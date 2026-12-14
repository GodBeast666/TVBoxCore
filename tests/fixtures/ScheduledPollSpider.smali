.class public final Lcom/github/catvod/spider/ScheduledPollSpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;

.field public ticks:I
.field private executor:Ljava/util/concurrent/ScheduledExecutorService;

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
    .locals 1
    const-string v0, "{}"
    return-object v0
.end method

.method public run()V
    .registers 2
    iget v0, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    add-int/lit8 v0, v0, 1
    iput v0, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    return-void
.end method

.method public playerContent(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;
    .locals 10
    const-string v7, "repeat"
    invoke-virtual {v7, p2}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v7
    if-eqz v7, :reuse
    const/4 v7, 0x1
    invoke-static {v7}, Ljava/util/concurrent/Executors;->newScheduledThreadPool(I)Ljava/util/concurrent/ScheduledExecutorService;
    move-result-object v0
    move-object v1, p0
    const-wide/16 v2, 0x2d
    const-wide/16 v4, 0x14
    sget-object v6, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface/range {v0 .. v6}, Ljava/util/concurrent/ScheduledExecutorService;->scheduleWithFixedDelay(Ljava/lang/Runnable;JJLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;
    move-result-object v7
    const-wide/16 v8, 0x5
    invoke-static {v8, v9}, Ljava/lang/Thread;->sleep(J)V
    iget v8, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    if-nez v8, :bad
    const/16 v8, 0x28
    :wait
    const-wide/16 v2, 0x19
    invoke-static {v2, v3}, Landroid/os/SystemClock;->sleep(J)V
    iget v9, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    const/4 v4, 0x2
    if-ge v9, v4, :confirmed
    add-int/lit8 v8, v8, -1
    if-nez v8, :wait
    goto :bad
    :confirmed
    const/4 v8, 0x0
    invoke-interface {v7, v8}, Ljava/util/concurrent/ScheduledFuture;->cancel(Z)Z
    move-result v8
    if-eqz v8, :bad
    check-cast v7, Ljava/util/concurrent/Future;
    invoke-interface {v7}, Ljava/util/concurrent/Future;->isCancelled()Z
    move-result v8
    if-eqz v8, :bad
    const-wide/16 v2, 0x50
    invoke-static {v2, v3}, Ljava/lang/Thread;->sleep(J)V
    iget v8, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    if-ne v8, v9, :bad
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    invoke-static {}, Ljava/util/concurrent/Executors;->newSingleThreadScheduledExecutor()Ljava/util/concurrent/ScheduledExecutorService;
    move-result-object v0
    iput-object v0, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->executor:Ljava/util/concurrent/ScheduledExecutorService;
    const/4 v8, 0x0
    iput v8, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    const-wide/16 v2, 0x7530
    invoke-interface/range {v0 .. v6}, Ljava/util/concurrent/ScheduledExecutorService;->scheduleAtFixedRate(Ljava/lang/Runnable;JJLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;
    const-string v7, "confirmed"
    return-object v7
    :reuse
    iget v8, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->ticks:I
    if-nez v8, :bad
    iget-object v0, p0, Lcom/github/catvod/spider/ScheduledPollSpider;->executor:Ljava/util/concurrent/ScheduledExecutorService;
    move-object v1, p0
    const-wide/16 v2, 0x7530
    sget-object v4, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface {v0, v1, v2, v3, v4}, Ljava/util/concurrent/ScheduledExecutorService;->schedule(Ljava/lang/Runnable;JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/ScheduledFuture;
    move-result-object v7
    invoke-interface {v0}, Ljava/util/concurrent/ScheduledExecutorService;->shutdownNow()Ljava/util/List;
    move-result-object v8
    invoke-interface {v8}, Ljava/util/List;->size()I
    move-result v8
    const/4 v9, 0x1
    if-ne v8, v9, :bad
    invoke-interface {v7}, Ljava/util/concurrent/ScheduledFuture;->isCancelled()Z
    move-result v8
    if-eqz v8, :bad
    const-wide/16 v2, 0x1f4
    invoke-interface {v0, v2, v3, v4}, Ljava/util/concurrent/ExecutorService;->awaitTermination(JLjava/util/concurrent/TimeUnit;)Z
    move-result v8
    if-eqz v8, :bad
    const-string v7, "terminated"
    return-object v7
    :bad
    const-string v7, "failed"
    return-object v7
.end method
