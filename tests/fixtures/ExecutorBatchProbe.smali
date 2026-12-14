.class public LExecutorBatchProbe;
.super Ljava/lang/Object;
.implements Ljava/util/concurrent/Callable;
.implements Ljava/lang/Runnable;
.implements Ljava/util/concurrent/ThreadFactory;
.field private result:I
.field private queue:Ljava/util/concurrent/BlockingQueue;
.field private latch:Ljava/util/concurrent/CountDownLatch;

.method public constructor <init>(I)V
    .registers 2
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    iput p1, p0, LExecutorBatchProbe;->result:I
    return-void
.end method

.method public call()Ljava/lang/Object;
    .registers 3
    iget v0, p0, LExecutorBatchProbe;->result:I
    const/16 v1, 99
    if-ne v0, v1, :normal
    new-instance v0, Ljava/lang/IllegalStateException;
    invoke-direct {v0}, Ljava/lang/IllegalStateException;-><init>()V
    throw v0
    :normal
    if-gez v0, :box
    const-wide/16 v0, 0x1770
    invoke-static {v0, v1}, Ljava/lang/Thread;->sleep(J)V
    const/4 v0, -0x1
    :box
    invoke-static {v0}, Ljava/lang/Integer;->valueOf(I)Ljava/lang/Integer;
    move-result-object v0
    return-object v0
.end method

.method public static batch()I
    .registers 9
    const/4 v0, 0x2
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, Ljava/util/ArrayList;
    invoke-direct {v1}, Ljava/util/ArrayList;-><init>()V
    new-instance v2, LExecutorBatchProbe;
    const/4 v3, 0x3
    invoke-direct {v2, v3}, LExecutorBatchProbe;-><init>(I)V
    invoke-virtual {v1, v2}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    new-instance v2, LExecutorBatchProbe;
    const/4 v3, 0x7
    invoke-direct {v2, v3}, LExecutorBatchProbe;-><init>(I)V
    invoke-virtual {v1, v2}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    const-wide/16 v2, 0x2
    sget-object v4, Ljava/util/concurrent/TimeUnit;->SECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface {v0, v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorService;->invokeAll(Ljava/util/Collection;JLjava/util/concurrent/TimeUnit;)Ljava/util/List;
    move-result-object v5
    const/4 v6, 0x0
    invoke-interface {v5, v6}, Ljava/util/List;->get(I)Ljava/lang/Object;
    move-result-object v7
    check-cast v7, Ljava/util/concurrent/Future;
    invoke-interface {v7}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v7
    check-cast v7, Ljava/lang/Integer;
    invoke-virtual {v7}, Ljava/lang/Integer;->intValue()I
    move-result v7
    mul-int/lit8 v7, v7, 0xa
    const/4 v6, 0x1
    invoke-interface {v5, v6}, Ljava/util/List;->get(I)Ljava/lang/Object;
    move-result-object v8
    check-cast v8, Ljava/util/concurrent/Future;
    invoke-interface {v8}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v8
    check-cast v8, Ljava/lang/Integer;
    invoke-virtual {v8}, Ljava/lang/Integer;->intValue()I
    move-result v8
    add-int/2addr v7, v8
    const-wide/16 v2, 0x0
    invoke-interface {v0, v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorService;->invokeAll(Ljava/util/Collection;JLjava/util/concurrent/TimeUnit;)Ljava/util/List;
    move-result-object v5
    invoke-interface {v5, v6}, Ljava/util/List;->get(I)Ljava/lang/Object;
    move-result-object v8
    check-cast v8, Ljava/util/concurrent/Future;
    invoke-interface {v8}, Ljava/util/concurrent/Future;->isCancelled()Z
    move-result v8
    if-eqz v8, :finish
    add-int/lit8 v7, v7, 0x64
    :finish
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    return v7
.end method

.method public static interruptBatch()I
    .registers 7
    const/4 v0, 0x1
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, LExecutorBatchProbe;
    const/4 v2, -0x1
    invoke-direct {v1, v2}, LExecutorBatchProbe;-><init>(I)V
    invoke-interface {v0, v1}, Ljava/util/concurrent/ExecutorService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v5
    const-wide/16 v2, 0x14
    sget-object v4, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    :wait_start
    invoke-interface {v5, v2, v3, v4}, Ljava/util/concurrent/Future;->get(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;
    :wait_end
    .catch Ljava/util/concurrent/TimeoutException; {:wait_start .. :wait_end} :timed_out
    const/4 v6, -0x1
    return v6
    :timed_out
    move-exception v6
    const/4 v6, 0x1
    invoke-interface {v5, v6}, Ljava/util/concurrent/Future;->cancel(Z)Z
    invoke-static {v1}, Ljava/util/Collections;->singletonList(Ljava/lang/Object;)Ljava/util/List;
    move-result-object v1
    const-wide/16 v2, 0x12c
    sget-object v4, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface {v0, v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorService;->invokeAll(Ljava/util/Collection;JLjava/util/concurrent/TimeUnit;)Ljava/util/List;
    move-result-object v5
    const/4 v6, 0x0
    invoke-interface {v5, v6}, Ljava/util/List;->get(I)Ljava/lang/Object;
    move-result-object v5
    check-cast v5, Ljava/util/concurrent/Future;
    invoke-interface {v5}, Ljava/util/concurrent/Future;->isCancelled()Z
    move-result v6
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    return v6
.end method

.method public static main([Ljava/lang/String;)V
    .registers 3
    sget-object v0, Ljava/lang/System;->out:Ljava/io/PrintStream;
    invoke-static {}, LExecutorBatchProbe;->batch()I
    move-result v1
    invoke-virtual {v0, v1}, Ljava/io/PrintStream;->println(I)V
    invoke-static {}, LExecutorBatchProbe;->interruptBatch()I
    move-result v1
    invoke-virtual {v0, v1}, Ljava/io/PrintStream;->println(I)V
    return-void
.end method

.method public declared-synchronized run()V
    .registers 2
    const/16 v0, 0x2a
    iput v0, p0, LExecutorBatchProbe;->result:I
    iget-object v0, p0, LExecutorBatchProbe;->queue:Ljava/util/concurrent/BlockingQueue;
    if-eqz v0, :checkLatch
    invoke-interface {v0, p0}, Ljava/util/concurrent/BlockingQueue;->put(Ljava/lang/Object;)V
    :checkLatch
    iget-object v0, p0, LExecutorBatchProbe;->latch:Ljava/util/concurrent/CountDownLatch;
    if-eqz v0, :endRun
    invoke-virtual {v0}, Ljava/util/concurrent/CountDownLatch;->countDown()V
    :endRun
    return-void
.end method

.method public static executeBatch()I
    .registers 7
    const/4 v0, 0x1
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, LExecutorBatchProbe;
    const/4 v2, 0x0
    invoke-direct {v1, v2}, LExecutorBatchProbe;-><init>(I)V
    monitor-enter v1
    invoke-interface {v0, v1}, Ljava/util/concurrent/Executor;->execute(Ljava/lang/Runnable;)V
    iget v2, v1, LExecutorBatchProbe;->result:I
    monitor-exit v1
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    const-wide/16 v3, 0x2
    sget-object v5, Ljava/util/concurrent/TimeUnit;->SECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface {v0, v3, v4, v5}, Ljava/util/concurrent/ExecutorService;->awaitTermination(JLjava/util/concurrent/TimeUnit;)Z
    move-result v6
    if-eqz v6, :fail
    if-nez v2, :fail
    iget v2, v1, LExecutorBatchProbe;->result:I
    return v2
    :fail
    const/4 v2, -0x1
    return v2
.end method

.method public static timedCompletionPoll()I
    .registers 7
    const/4 v0, 0x1
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, Ljava/util/concurrent/ExecutorCompletionService;
    invoke-direct {v1, v0}, Ljava/util/concurrent/ExecutorCompletionService;-><init>(Ljava/util/concurrent/Executor;)V
    sget-object v4, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    const-wide/16 v2, 0x14
    invoke-virtual {v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorCompletionService;->poll(JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/Future;
    move-result-object v5
    if-nez v5, :fail
    new-instance v5, LExecutorBatchProbe;
    const/16 v6, 0x2a
    invoke-direct {v5, v6}, LExecutorBatchProbe;-><init>(I)V
    invoke-virtual {v1, v5}, Ljava/util/concurrent/ExecutorCompletionService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v5
    const-wide/16 v2, 0x7d0
    invoke-virtual {v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorCompletionService;->poll(JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/Future;
    move-result-object v6
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    if-ne v5, v6, :fail
    const-wide/16 v2, 0x0
    invoke-interface {v6, v2, v3, v4}, Ljava/util/concurrent/Future;->get(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;
    move-result-object v6
    check-cast v6, Ljava/lang/Integer;
    invoke-virtual {v6}, Ljava/lang/Integer;->intValue()I
    move-result v6
    return v6
    :fail
    const/4 v6, -0x1
    return v6
.end method

.method public newThread(Ljava/lang/Runnable;)Ljava/lang/Thread;
    .registers 4
    const/16 v0, 0x2a
    iput v0, p0, LExecutorBatchProbe;->result:I
    new-instance v0, Ljava/lang/Thread;
    const-string v1, "cached fixture"
    invoke-direct {v0, p1, v1}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;Ljava/lang/String;)V
    return-object v0
.end method

.method public static cachedFactory()I
    .registers 5
    new-instance v0, LExecutorBatchProbe;
    const/4 v1, 0x0
    invoke-direct {v0, v1}, LExecutorBatchProbe;-><init>(I)V
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newCachedThreadPool(Ljava/util/concurrent/ThreadFactory;)Ljava/util/concurrent/ExecutorService;
    move-result-object v1
    invoke-interface {v1, v0}, Ljava/util/concurrent/ExecutorService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v2
    invoke-interface {v2}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v3
    invoke-interface {v1}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    check-cast v3, Ljava/lang/Integer;
    invoke-virtual {v3}, Ljava/lang/Integer;->intValue()I
    move-result v4
    return v4
.end method

.method public static longCompletionPoll()I
    .registers 6
    const/4 v0, 0x1
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newFixedThreadPool(I)Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, Ljava/util/concurrent/ExecutorCompletionService;
    invoke-direct {v1, v0}, Ljava/util/concurrent/ExecutorCompletionService;-><init>(Ljava/util/concurrent/Executor;)V
    new-instance v5, LExecutorBatchProbe;
    const/4 v4, -0x1
    invoke-direct {v5, v4}, LExecutorBatchProbe;-><init>(I)V
    invoke-virtual {v1, v5}, Ljava/util/concurrent/ExecutorCompletionService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v5
    sget-object v4, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    const-wide/16 v2, 0x1f40
    invoke-virtual {v1, v2, v3, v4}, Ljava/util/concurrent/ExecutorCompletionService;->poll(JLjava/util/concurrent/TimeUnit;)Ljava/util/concurrent/Future;
    move-result-object v1
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdownNow()Ljava/util/List;
    if-ne v1, v5, :fail
    const/4 v0, 0x1
    return v0
    :fail
    const/4 v0, 0x0
    return v0
.end method

.method public static singleExecutor()I
    .registers 5
    invoke-static {}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor()Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    new-instance v1, LExecutorBatchProbe;
    const/16 v2, 0x17
    invoke-direct {v1, v2}, LExecutorBatchProbe;-><init>(I)V
    invoke-interface {v0, v1}, Ljava/util/concurrent/ExecutorService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v1
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    invoke-interface {v1}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v1
    check-cast v1, Ljava/lang/Integer;
    invoke-virtual {v1}, Ljava/lang/Integer;->intValue()I
    move-result v1
    return v1
.end method

.method public static singleFactory()I
    .registers 7
    new-instance v0, LExecutorBatchProbe;
    const/4 v1, 0x0
    invoke-direct {v0, v1}, LExecutorBatchProbe;-><init>(I)V
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor(Ljava/util/concurrent/ThreadFactory;)Ljava/util/concurrent/ExecutorService;
    move-result-object v1
    new-instance v2, Ljava/util/concurrent/ExecutorCompletionService;
    invoke-direct {v2, v1}, Ljava/util/concurrent/ExecutorCompletionService;-><init>(Ljava/util/concurrent/Executor;)V
    invoke-virtual {v2, v0}, Ljava/util/concurrent/ExecutorCompletionService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v3
    invoke-virtual {v2, v0}, Ljava/util/concurrent/ExecutorCompletionService;->submit(Ljava/util/concurrent/Callable;)Ljava/util/concurrent/Future;
    move-result-object v4
    invoke-interface {v1}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    invoke-virtual {v2}, Ljava/util/concurrent/ExecutorCompletionService;->take()Ljava/util/concurrent/Future;
    move-result-object v5
    if-ne v3, v5, :fail
    invoke-virtual {v2}, Ljava/util/concurrent/ExecutorCompletionService;->take()Ljava/util/concurrent/Future;
    move-result-object v5
    if-ne v4, v5, :fail
    invoke-interface {v5}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v6
    check-cast v6, Ljava/lang/Integer;
    invoke-virtual {v6}, Ljava/lang/Integer;->intValue()I
    move-result v6
    return v6
    :fail
    const/4 v6, -0x1
    return v6
.end method

.method public static nullSingleFactory()V
    .registers 1
    const/4 v0, 0x0
    invoke-static {v0}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor(Ljava/util/concurrent/ThreadFactory;)Ljava/util/concurrent/ExecutorService;
    return-void
.end method

.method public static atomicLong()J
    .registers 6
    new-instance v0, Ljava/util/concurrent/atomic/AtomicLong;
    invoke-direct {v0}, Ljava/util/concurrent/atomic/AtomicLong;-><init>()V
    invoke-virtual {v0}, Ljava/util/concurrent/atomic/AtomicLong;->get()J
    move-result-wide v1
    const-wide/16 v3, 0x0
    cmp-long v5, v1, v3
    if-nez v5, :fail
    new-instance v0, Ljava/util/concurrent/atomic/AtomicLong;
    const-wide v3, 0x7fffffffffffffffL
    invoke-direct {v0, v3, v4}, Ljava/util/concurrent/atomic/AtomicLong;-><init>(J)V
    invoke-virtual {v0}, Ljava/util/concurrent/atomic/AtomicLong;->get()J
    move-result-wide v1
    cmp-long v5, v1, v3
    if-nez v5, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/atomic/AtomicLong;->incrementAndGet()J
    move-result-wide v1
    const-wide v3, -0x8000000000000000L
    cmp-long v5, v1, v3
    if-nez v5, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/atomic/AtomicLong;->get()J
    move-result-wide v1
    return-wide v1
    :fail
    const-wide/16 v1, -0x1
    return-wide v1
.end method

.method public static directPool()I
    .registers 12
    new-instance v0, Ljava/util/concurrent/ThreadPoolExecutor;
    const/4 v1, 0x0
    const/4 v2, 0x1
    const-wide/16 v3, 0x1
    sget-object v5, Ljava/util/concurrent/TimeUnit;->SECONDS:Ljava/util/concurrent/TimeUnit;
    new-instance v6, Ljava/util/concurrent/SynchronousQueue;
    invoke-direct {v6}, Ljava/util/concurrent/SynchronousQueue;-><init>()V
    invoke-static {}, Ljava/util/concurrent/Executors;->defaultThreadFactory()Ljava/util/concurrent/ThreadFactory;
    move-result-object v7
    new-instance v8, Ljava/util/concurrent/ThreadPoolExecutor$CallerRunsPolicy;
    invoke-direct {v8}, Ljava/util/concurrent/ThreadPoolExecutor$CallerRunsPolicy;-><init>()V
    invoke-direct/range {v0 .. v8}, Ljava/util/concurrent/ThreadPoolExecutor;-><init>(IIJLjava/util/concurrent/TimeUnit;Ljava/util/concurrent/BlockingQueue;Ljava/util/concurrent/ThreadFactory;Ljava/util/concurrent/RejectedExecutionHandler;)V
    new-instance v9, LExecutorBatchProbe;
    invoke-direct {v9, v1}, LExecutorBatchProbe;-><init>(I)V
    new-instance v10, LExecutorBatchProbe;
    invoke-direct {v10, v1}, LExecutorBatchProbe;-><init>(I)V
    monitor-enter v9
    invoke-virtual {v0, v9}, Ljava/util/concurrent/ThreadPoolExecutor;->execute(Ljava/lang/Runnable;)V
    invoke-virtual {v0, v10}, Ljava/util/concurrent/ThreadPoolExecutor;->execute(Ljava/lang/Runnable;)V
    iget v11, v10, LExecutorBatchProbe;->result:I
    monitor-exit v9
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    invoke-virtual {v0, v3, v4, v5}, Ljava/util/concurrent/ThreadPoolExecutor;->awaitTermination(JLjava/util/concurrent/TimeUnit;)Z
    move-result v2
    if-eqz v2, :fail
    iget v2, v9, LExecutorBatchProbe;->result:I
    if-ne v2, v11, :fail
    return v11
    :fail
    return v1
.end method

.method public static invalidPool()I
    .registers 7
    new-instance v0, Ljava/util/concurrent/ThreadPoolExecutor;
    const/4 v1, 0x2
    const/4 v2, 0x1
    const-wide/16 v3, 0x1
    sget-object v5, Ljava/util/concurrent/TimeUnit;->SECONDS:Ljava/util/concurrent/TimeUnit;
    new-instance v6, Ljava/util/concurrent/LinkedBlockingQueue;
    invoke-direct {v6}, Ljava/util/concurrent/LinkedBlockingQueue;-><init>()V
    :start
    invoke-direct/range {v0 .. v6}, Ljava/util/concurrent/ThreadPoolExecutor;-><init>(IIJLjava/util/concurrent/TimeUnit;Ljava/util/concurrent/BlockingQueue;)V
    :end
    .catch Ljava/lang/IllegalArgumentException; {:start .. :end} :caught
    return v1
    :caught
    move-exception v0
    const/16 v1, 0x2a
    return v1
.end method

.method public static handoff()I
    .registers 7
    new-instance v0, Ljava/util/concurrent/SynchronousQueue;
    const/4 v1, 0x1
    invoke-direct {v0, v1}, Ljava/util/concurrent/SynchronousQueue;-><init>(Z)V
    new-instance v2, LExecutorBatchProbe;
    invoke-direct {v2, v1}, LExecutorBatchProbe;-><init>(I)V
    invoke-virtual {v0, v2}, Ljava/util/concurrent/SynchronousQueue;->offer(Ljava/lang/Object;)Z
    move-result v3
    if-nez v3, :fail
    iput-object v0, v2, LExecutorBatchProbe;->queue:Ljava/util/concurrent/BlockingQueue;
    invoke-static {}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor()Ljava/util/concurrent/ExecutorService;
    move-result-object v3
    invoke-interface {v3, v2}, Ljava/util/concurrent/ExecutorService;->execute(Ljava/lang/Runnable;)V
    const-wide/16 v4, 0x2
    sget-object v6, Ljava/util/concurrent/TimeUnit;->SECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-interface {v0, v4, v5, v6}, Ljava/util/concurrent/BlockingQueue;->poll(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;
    move-result-object v4
    invoke-interface {v3}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    if-ne v4, v2, :fail
    iget v1, v2, LExecutorBatchProbe;->result:I
    :fail
    return v1
.end method

.method public static linkedDrain()I
    .registers 5
    new-instance v0, Ljava/util/concurrent/LinkedBlockingQueue;
    const/4 v1, 0x2
    invoke-direct {v0, v1}, Ljava/util/concurrent/LinkedBlockingQueue;-><init>(I)V
    new-instance v2, Ljava/util/ArrayList;
    invoke-direct {v2}, Ljava/util/ArrayList;-><init>()V
    const-string v3, "test"
    invoke-virtual {v0, v3}, Ljava/util/concurrent/LinkedBlockingQueue;->offer(Ljava/lang/Object;)Z
    invoke-virtual {v0, v3}, Ljava/util/concurrent/LinkedBlockingQueue;->offer(Ljava/lang/Object;)Z
    const/4 v1, 0x1
    invoke-virtual {v0, v2, v1}, Ljava/util/concurrent/LinkedBlockingQueue;->drainTo(Ljava/util/Collection;I)I
    move-result v4
    if-ne v4, v1, :fail
    invoke-virtual {v2}, Ljava/util/ArrayList;->size()I
    move-result v4
    if-ne v4, v1, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/LinkedBlockingQueue;->size()I
    move-result v4
    if-ne v4, v1, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/LinkedBlockingQueue;->clear()V
    invoke-virtual {v0}, Ljava/util/concurrent/LinkedBlockingQueue;->size()I
    move-result v4
    if-nez v4, :fail
    const/16 v1, 0x2a
    :fail
    return v1
.end method

.method public static latch()I
    .registers 6
    new-instance v0, Ljava/util/concurrent/CountDownLatch;
    const/4 v1, 0x1
    invoke-direct {v0, v1}, Ljava/util/concurrent/CountDownLatch;-><init>(I)V
    new-instance v2, LExecutorBatchProbe;
    invoke-direct {v2, v1}, LExecutorBatchProbe;-><init>(I)V
    iput-object v0, v2, LExecutorBatchProbe;->latch:Ljava/util/concurrent/CountDownLatch;
    invoke-static {}, Ljava/util/concurrent/Executors;->defaultThreadFactory()Ljava/util/concurrent/ThreadFactory;
    move-result-object v3
    invoke-static {v3}, Ljava/util/concurrent/Executors;->newSingleThreadScheduledExecutor(Ljava/util/concurrent/ThreadFactory;)Ljava/util/concurrent/ScheduledExecutorService;
    move-result-object v3
    invoke-interface {v3, v2}, Ljava/util/concurrent/Executor;->execute(Ljava/lang/Runnable;)V
    invoke-virtual {v0}, Ljava/util/concurrent/CountDownLatch;->await()V
    invoke-interface {v3}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    iget v1, v2, LExecutorBatchProbe;->result:I
    return v1
.end method

.method public static lockAndPermits()I
    .registers 5
    new-instance v0, Ljava/util/concurrent/locks/ReentrantLock;
    invoke-direct {v0}, Ljava/util/concurrent/locks/ReentrantLock;-><init>()V
    monitor-enter v0
    invoke-virtual {v0}, Ljava/util/concurrent/locks/ReentrantLock;->isLocked()Z
    move-result v1
    monitor-exit v0
    if-nez v1, :fail
    invoke-interface {v0}, Ljava/util/concurrent/locks/Lock;->lock()V
    invoke-virtual {v0}, Ljava/util/concurrent/locks/ReentrantLock;->tryLock()Z
    move-result v1
    if-eqz v1, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/locks/ReentrantLock;->getHoldCount()I
    move-result v1
    const/4 v2, 0x2
    if-ne v1, v2, :fail
    invoke-virtual {v0}, Ljava/util/concurrent/locks/ReentrantLock;->unlock()V
    invoke-interface {v0}, Ljava/util/concurrent/locks/Lock;->unlock()V
    new-instance v0, Ljava/util/concurrent/Semaphore;
    invoke-direct {v0, v2}, Ljava/util/concurrent/Semaphore;-><init>(I)V
    invoke-virtual {v0, v2}, Ljava/util/concurrent/Semaphore;->acquire(I)V
    invoke-virtual {v0}, Ljava/util/concurrent/Semaphore;->tryAcquire()Z
    move-result v1
    if-nez v1, :fail
    invoke-virtual {v0, v2}, Ljava/util/concurrent/Semaphore;->release(I)V
    invoke-virtual {v0}, Ljava/util/concurrent/Semaphore;->availablePermits()I
    move-result v1
    if-ne v1, v2, :fail
    const/16 v1, 0x2a
    :fail
    return v1
.end method

.method public static timeout()I
    .registers 6
    new-instance v0, Ljava/util/concurrent/SynchronousQueue;
    invoke-direct {v0}, Ljava/util/concurrent/SynchronousQueue;-><init>()V
    const-wide/16 v1, 0x1
    sget-object v3, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    invoke-virtual {v0, v1, v2, v3}, Ljava/util/concurrent/SynchronousQueue;->poll(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;
    move-result-object v4
    if-nez v4, :fail
    const-string v5, "after timeout"
    invoke-virtual {v0, v5}, Ljava/util/concurrent/SynchronousQueue;->offer(Ljava/lang/Object;)Z
    move-result v4
    if-nez v4, :fail
    const/16 v4, 0x2a
    return v4
    :fail
    const/4 v4, 0x0
    return v4
.end method

.method public static rejectAfterShutdown()I
    .registers 3
    invoke-static {}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor()Ljava/util/concurrent/ExecutorService;
    move-result-object v0
    invoke-interface {v0}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    new-instance v1, LExecutorBatchProbe;
    const/4 v2, 0x1
    invoke-direct {v1, v2}, LExecutorBatchProbe;-><init>(I)V
    :start
    invoke-interface {v0, v1}, Ljava/util/concurrent/Executor;->execute(Ljava/lang/Runnable;)V
    :end
    .catch Ljava/util/concurrent/RejectedExecutionException; {:start .. :end} :caught
    return v2
    :caught
    move-exception v0
    const/16 v2, 0x2a
    return v2
.end method

.method public static futureThread()I
    .registers 5
    const/16 v0, 42
    new-instance v1, LExecutorBatchProbe;
    invoke-direct {v1, v0}, LExecutorBatchProbe;-><init>(I)V
    new-instance v2, Ljava/util/concurrent/FutureTask;
    invoke-direct {v2, v1}, Ljava/util/concurrent/FutureTask;-><init>(Ljava/util/concurrent/Callable;)V
    new-instance v3, Ljava/lang/Thread;
    invoke-direct {v3, v2}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v3}, Ljava/lang/Thread;->start()V
    invoke-virtual {v2}, Ljava/util/concurrent/FutureTask;->get()Ljava/lang/Object;
    move-result-object v4
    const/4 v0, 0
    iput v0, v1, LExecutorBatchProbe;->result:I
    invoke-interface {v2}, Ljava/lang/Runnable;->run()V
    invoke-interface {v2}, Ljava/util/concurrent/Future;->get()Ljava/lang/Object;
    move-result-object v2
    if-ne v2, v4, :bad
    check-cast v4, Ljava/lang/Integer;
    invoke-virtual {v4}, Ljava/lang/Integer;->intValue()I
    move-result v0
    :bad
    return v0
.end method

.method public static futurePool()I
    .registers 5
    const/4 v0, 0
    new-instance v1, LExecutorBatchProbe;
    invoke-direct {v1, v0}, LExecutorBatchProbe;-><init>(I)V
    new-instance v2, Ljava/util/concurrent/FutureTask;
    invoke-direct {v2, v1, v1}, Ljava/util/concurrent/FutureTask;-><init>(Ljava/lang/Runnable;Ljava/lang/Object;)V
    invoke-static {}, Ljava/util/concurrent/Executors;->newSingleThreadExecutor()Ljava/util/concurrent/ExecutorService;
    move-result-object v3
    invoke-interface {v3, v2}, Ljava/util/concurrent/Executor;->execute(Ljava/lang/Runnable;)V
    invoke-interface {v2}, Ljava/util/concurrent/RunnableFuture;->get()Ljava/lang/Object;
    move-result-object v4
    invoke-interface {v3}, Ljava/util/concurrent/ExecutorService;->shutdown()V
    if-ne v4, v1, :bad
    iget v0, v1, LExecutorBatchProbe;->result:I
    :bad
    return v0
.end method

.method public static futureCancel()I
    .registers 4
    const/4 v0, 0
    new-instance v1, LExecutorBatchProbe;
    invoke-direct {v1, v0}, LExecutorBatchProbe;-><init>(I)V
    new-instance v2, Ljava/util/concurrent/FutureTask;
    invoke-direct {v2, v1, v1}, Ljava/util/concurrent/FutureTask;-><init>(Ljava/lang/Runnable;Ljava/lang/Object;)V
    invoke-virtual {v2, v0}, Ljava/util/concurrent/FutureTask;->cancel(Z)Z
    move-result v3
    if-eqz v3, :bad
    invoke-virtual {v2}, Ljava/util/concurrent/FutureTask;->run()V
    iget v3, v1, LExecutorBatchProbe;->result:I
    if-nez v3, :bad
    :try
    invoke-virtual {v2}, Ljava/util/concurrent/FutureTask;->get()Ljava/lang/Object;
    :end
    .catch Ljava/util/concurrent/CancellationException; {:try .. :end} :caught
    :bad
    return v0
    :caught
    move-exception v3
    const/16 v0, 42
    return v0
.end method

.method public static futureFailure()I
    .registers 4
    const/16 v0, 99
    new-instance v1, LExecutorBatchProbe;
    invoke-direct {v1, v0}, LExecutorBatchProbe;-><init>(I)V
    new-instance v2, Ljava/util/concurrent/FutureTask;
    invoke-direct {v2, v1}, Ljava/util/concurrent/FutureTask;-><init>(Ljava/util/concurrent/Callable;)V
    invoke-virtual {v2}, Ljava/util/concurrent/FutureTask;->run()V
    :try
    invoke-virtual {v2}, Ljava/util/concurrent/FutureTask;->get()Ljava/lang/Object;
    :end
    .catch Ljava/util/concurrent/ExecutionException; {:try .. :end} :caught
    return v0
    :caught
    move-exception v3
    const/16 v0, 42
    return v0
.end method
