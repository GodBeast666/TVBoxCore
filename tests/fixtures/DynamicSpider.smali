.class public final Lcom/github/catvod/spider/DynamicSpider;
.super Lfixture/lookup/LookupBase;

.field private static linked:I
.field private static failedLinks:I
.field private static field:J
.field private static mutable:Ljava/lang/invoke/MutableCallSite;
.field private static number:I
.field private counter:I
.field private static published:I
.field private static total:I
.field private static synchronizedUpdates:I
.field private static signal:I

.method private static notifyWorker()V
    .registers 2
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    monitor-enter v1
    const/4 v0, 1
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->signal:I
    invoke-virtual {v1}, Ljava/lang/Object;->notifyAll()V
    monitor-exit v1
    return-void
.end method

.method private static testWait()I
    .registers 4
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    monitor-enter v1
    const/4 v0, 0
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->signal:I
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->notifyFixture()Ljava/lang/Runnable;
    move-result-object v2
    new-instance v3, Ljava/lang/Thread;
    invoke-direct {v3, v2}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v3}, Ljava/lang/Thread;->start()V
    :waiting
    sget v0, Lcom/github/catvod/spider/DynamicSpider;->signal:I
    if-nez v0, :signaled
    invoke-virtual {v1}, Ljava/lang/Object;->wait()V
    goto :waiting
    :signaled
    monitor-exit v1
    return v0
.end method

.method private static updateSynchronized()V
    .registers 2
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    monitor-enter v1
    sget v0, Lcom/github/catvod/spider/DynamicSpider;->synchronizedUpdates:I
    add-int/lit8 v0, v0, 1
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->synchronizedUpdates:I
    monitor-exit v1
    return-void
.end method

.method private static totalHandle()Ljava/lang/invoke/VarHandle;
    .registers 5
    invoke-static {}, Ljava/lang/invoke/MethodHandles;->lookup()Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v0
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    const-string v2, "total"
    sget-object v3, Ljava/lang/Integer;->TYPE:Ljava/lang/Class;
    invoke-virtual {v0, v1, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findStaticVarHandle(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/VarHandle;
    move-result-object v0
    return-object v0
.end method

.method private static worker()V
    .registers 3
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->totalHandle()Ljava/lang/invoke/VarHandle;
    move-result-object v0
    const/16 v1, 71
    sput v1, Lcom/github/catvod/spider/DynamicSpider;->published:I
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->updateSynchronized()V
    const/4 v1, 1
    invoke-polymorphic {v0, v1}, Ljava/lang/invoke/VarHandle;->getAndAddRelease([Ljava/lang/Object;)Ljava/lang/Object;, (I)I
    move-result v2
    return-void
.end method

.method private static testThreads()I
    .registers 9
    const/4 v0, 0
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->published:I
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->total:I
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->synchronizedUpdates:I
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->workerFixture()Ljava/lang/Runnable;
    move-result-object v1
    new-instance v2, Ljava/lang/Thread;
    new-instance v3, Ljava/lang/Thread;
    invoke-direct {v2, v1}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-direct {v3, v1}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v2}, Ljava/lang/Thread;->start()V
    invoke-virtual {v3}, Ljava/lang/Thread;->start()V
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->totalHandle()Ljava/lang/invoke/VarHandle;
    move-result-object v4
    const/4 v5, 2
    :wait_publish
    invoke-polymorphic {v4}, Ljava/lang/invoke/VarHandle;->getAcquire([Ljava/lang/Object;)Ljava/lang/Object;, ()I
    move-result v6
    if-eq v5, v6, :published
    invoke-static {}, Ljava/lang/Thread;->yield()V
    goto :wait_publish
    :published
    sget v7, Lcom/github/catvod/spider/DynamicSpider;->published:I
    invoke-virtual {v2}, Ljava/lang/Thread;->join()V
    invoke-virtual {v3}, Ljava/lang/Thread;->join()V
    sget v8, Lcom/github/catvod/spider/DynamicSpider;->synchronizedUpdates:I
    add-int v7, v7, v8
    return v7
.end method

.method private static viewEdges()Ljava/lang/String;
    .registers 9
    const-class v0, [I
    sget-object v1, Ljava/nio/ByteOrder;->BIG_ENDIAN:Ljava/nio/ByteOrder;
    invoke-static {v0, v1}, Ljava/lang/invoke/MethodHandles;->byteBufferViewVarHandle(Ljava/lang/Class;Ljava/nio/ByteOrder;)Ljava/lang/invoke/VarHandle;
    move-result-object v2
    const/16 v3, 8
    invoke-static {v3}, Ljava/nio/ByteBuffer;->allocateDirect(I)Ljava/nio/ByteBuffer;
    move-result-object v3
    const/4 v4, 0
    const/4 v5, 7
    invoke-polymorphic {v2, v3, v4, v5}, Ljava/lang/invoke/VarHandle;->setVolatile([Ljava/lang/Object;)V, (Ljava/nio/ByteBuffer;II)V
    invoke-polymorphic {v2, v3, v4}, Ljava/lang/invoke/VarHandle;->getVolatile([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/nio/ByteBuffer;I)I
    move-result v6
    const/4 v7, 1
    :try_align
    invoke-polymorphic {v2, v3, v7}, Ljava/lang/invoke/VarHandle;->getVolatile([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/nio/ByteBuffer;I)I
    move-result v8
    :end_align
    const-string v0, "unaligned accepted"
    return-object v0
    .catch Ljava/lang/IllegalStateException; {:try_align .. :end_align} :aligned
    :aligned
    move-exception v8
    invoke-virtual {v3}, Ljava/nio/ByteBuffer;->asReadOnlyBuffer()Ljava/nio/ByteBuffer;
    move-result-object v8
    :try_readonly
    invoke-polymorphic {v2, v8, v4, v5}, Ljava/lang/invoke/VarHandle;->set([Ljava/lang/Object;)V, (Ljava/nio/ByteBuffer;II)V
    :end_readonly
    const-string v0, "read-only accepted"
    return-object v0
    .catch Ljava/nio/ReadOnlyBufferException; {:try_readonly .. :end_readonly} :readonly
    :readonly
    move-exception v8
    const/4 v7, 6
    :try_bounds
    invoke-polymorphic {v2, v3, v7}, Ljava/lang/invoke/VarHandle;->get([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/nio/ByteBuffer;I)I
    move-result v8
    :end_bounds
    const-string v0, "out-of-bounds accepted"
    return-object v0
    .catch Ljava/lang/IndexOutOfBoundsException; {:try_bounds .. :end_bounds} :bounded
    :bounded
    move-exception v8
    invoke-static {v6}, Ljava/lang/String;->valueOf(I)Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method

.method private static testView()Ljava/lang/String;
    .registers 12
    const-class v0, [I
    sget-object v1, Ljava/nio/ByteOrder;->LITTLE_ENDIAN:Ljava/nio/ByteOrder;
    invoke-static {v0, v1}, Ljava/lang/invoke/MethodHandles;->byteArrayViewVarHandle(Ljava/lang/Class;Ljava/nio/ByteOrder;)Ljava/lang/invoke/VarHandle;
    move-result-object v2
    const/16 v3, 8
    new-array v3, v3, [B
    const/4 v4, 1
    const v5, 0x01020304
    invoke-polymorphic {v2, v3, v4, v5}, Ljava/lang/invoke/VarHandle;->set([Ljava/lang/Object;)V, ([BII)V
    aget-byte v6, v3, v4
    sget-object v1, Ljava/nio/ByteOrder;->BIG_ENDIAN:Ljava/nio/ByteOrder;
    invoke-static {v0, v1}, Ljava/lang/invoke/MethodHandles;->byteBufferViewVarHandle(Ljava/lang/Class;Ljava/nio/ByteOrder;)Ljava/lang/invoke/VarHandle;
    move-result-object v2
    invoke-static {v3}, Ljava/nio/ByteBuffer;->wrap([B)Ljava/nio/ByteBuffer;
    move-result-object v7
    invoke-virtual {v7, v4}, Ljava/nio/ByteBuffer;->position(I)Ljava/nio/ByteBuffer;
    move-result-object v7
    invoke-virtual {v7}, Ljava/nio/ByteBuffer;->slice()Ljava/nio/ByteBuffer;
    move-result-object v7
    const/4 v4, 0
    invoke-polymorphic {v2, v7, v4}, Ljava/lang/invoke/VarHandle;->get([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/nio/ByteBuffer;I)I
    move-result v8
    invoke-polymorphic {v2, v7, v4, v5}, Ljava/lang/invoke/VarHandle;->set([Ljava/lang/Object;)V, (Ljava/nio/ByteBuffer;II)V
    const/4 v4, 1
    aget-byte v9, v3, v4
    invoke-static {}, Ljava/lang/invoke/VarHandle;->fullFence()V
    invoke-custom {v6, v8, v9}, result("result", (III)Ljava/lang/String;, "\u0001/\u0001/\u0001")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method private static testCombinators()Ljava/lang/String;
    .registers 13
    const-method-handle v0, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->join(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    const-method-type v1, (Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    const/4 v2, 1
    const/4 v3, 0
    filled-new-array {v2, v3}, [I
    move-result-object v2
    invoke-static {v0, v1, v2}, Ljava/lang/invoke/MethodHandles;->permuteArguments(Ljava/lang/invoke/MethodHandle;Ljava/lang/invoke/MethodType;[I)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    const-method-handle v1, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->nextTarget(Ljava/lang/String;)Ljava/lang/String;
    filled-new-array {v1}, [Ljava/lang/invoke/MethodHandle;
    move-result-object v1
    invoke-static {v0, v3, v1}, Ljava/lang/invoke/MethodHandles;->filterArguments(Ljava/lang/invoke/MethodHandle;I[Ljava/lang/invoke/MethodHandle;)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    const-class v1, Ljava/lang/String;
    filled-new-array {v1}, [Ljava/lang/Class;
    move-result-object v1
    invoke-static {v0, v3, v1}, Ljava/lang/invoke/MethodHandles;->dropArguments(Ljava/lang/invoke/MethodHandle;I[Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    const-string v1, "ignored"
    const-string v2, "left"
    const-string v3, "right"
    const-method-handle v4, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->always()Z
    const-method-handle v5, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->fallback(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    invoke-static {v4, v0, v5}, Ljava/lang/invoke/MethodHandles;->guardWithTest(Ljava/lang/invoke/MethodHandle;Ljava/lang/invoke/MethodHandle;Ljava/lang/invoke/MethodHandle;)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    invoke-polymorphic {v0, v1, v2, v3}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method

.method private static always()Z
    .registers 1
    const/4 v0, 1
    return v0
.end method

.method private static fallback(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    .registers 3
    return-object p0
.end method

.method private specialValue()I
    .registers 2
    const/16 v0, 23
    return v0
.end method

.method private testLookup()I
    .registers 9
    invoke-static {}, Ljava/lang/invoke/MethodHandles;->lookup()Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v1
    const-string v0, "com.github.catvod.spider.DynamicSpider"
    invoke-virtual {v1, v0}, Ljava/lang/invoke/MethodHandles$Lookup;->findClass(Ljava/lang/String;)Ljava/lang/Class;
    move-result-object v0
    invoke-virtual {v1, v0}, Ljava/lang/invoke/MethodHandles$Lookup;->accessClass(Ljava/lang/Class;)Ljava/lang/Class;
    move-result-object v0
    invoke-static {v0, v1}, Ljava/lang/invoke/MethodHandles;->privateLookupIn(Ljava/lang/Class;Ljava/lang/invoke/MethodHandles$Lookup;)Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v1
    const-string v2, "counter"
    sget-object v3, Ljava/lang/Integer;->TYPE:Ljava/lang/Class;
    invoke-virtual {v1, v0, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findSetter(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v4
    const-string v5, "specialValue"
    const-method-type v6, ()I
    invoke-virtual {v1, v0, v5, v6, v0}, Ljava/lang/invoke/MethodHandles$Lookup;->findSpecial(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v5
    invoke-polymorphic {v5, p0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Lcom/github/catvod/spider/DynamicSpider;)I
    move-result v5
    invoke-polymorphic {v4, p0, v5}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Lcom/github/catvod/spider/DynamicSpider;I)V
    invoke-virtual {v1, v0, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findGetter(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v4
    invoke-polymorphic {v4, p0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Lcom/github/catvod/spider/DynamicSpider;)I
    move-result v5
    const/4 v6, 2
    invoke-virtual {v1, v6}, Ljava/lang/invoke/MethodHandles$Lookup;->dropLookupMode(I)Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v1
    :try_lookup
    invoke-virtual {v1, v0, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findGetter(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v4
    :end_lookup
    const/4 v0, -1
    return v0
    .catch Ljava/lang/IllegalAccessException; {:try_lookup .. :end_lookup} :denied
    :denied
    move-exception v7
    invoke-direct {p0}, Lcom/github/catvod/spider/DynamicSpider;->testProtectedLookup()I
    move-result v6
    add-int v5, v5, v6
    return v5
.end method

.method private testProtectedLookup()I
    .registers 6
    invoke-static {}, Ljava/lang/invoke/MethodHandles;->lookup()Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v0
    const-class v1, Lfixture/lookup/LookupBase;
    const-string v2, "protectedNumber"
    sget-object v3, Ljava/lang/Integer;->TYPE:Ljava/lang/Class;
    invoke-virtual {v0, v1, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findGetter(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    invoke-polymorphic {v0, p0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Lcom/github/catvod/spider/DynamicSpider;)I
    move-result v0
    return v0
.end method

.method private testReflection()I
    .registers 10
    const-class v0, Lfixture/lookup/LookupBase;
    const-string v1, "secret"
    const/4 v2, 0
    new-array v3, v2, [Ljava/lang/Class;
    new-array v4, v2, [Ljava/lang/Object;
    invoke-virtual {v0, v1, v3}, Ljava/lang/Class;->getDeclaredMethod(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;
    move-result-object v5
    :try_private
    invoke-virtual {v5, p0, v4}, Ljava/lang/reflect/Method;->invoke(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    :end_private
    const/4 v0, -1
    return v0
    .catch Ljava/lang/IllegalAccessException; {:try_private .. :end_private} :denied
    :denied
    move-exception v6
    const/4 v2, 1
    invoke-virtual {v5, v2}, Ljava/lang/reflect/Method;->setAccessible(Z)V
    invoke-virtual {v5, p0, v4}, Ljava/lang/reflect/Method;->invoke(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    check-cast v6, Ljava/lang/Integer;
    invoke-virtual {v6}, Ljava/lang/Integer;->intValue()I
    move-result v7
    const-string v1, "privateNumber"
    invoke-virtual {v0, v1}, Ljava/lang/Class;->getDeclaredField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v5
    invoke-virtual {v5}, Ljava/lang/reflect/Field;->trySetAccessible()Z
    move-result v2
    invoke-virtual {v5, p0}, Ljava/lang/reflect/Field;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    check-cast v6, Ljava/lang/Integer;
    invoke-virtual {v6}, Ljava/lang/Integer;->intValue()I
    move-result v8
    add-int v7, v7, v8
    const-string v1, "explode"
    invoke-virtual {v0, v1, v3}, Ljava/lang/Class;->getMethod(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;
    move-result-object v5
    :try_throw
    invoke-virtual {v5, p0, v4}, Ljava/lang/reflect/Method;->invoke(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    :end_throw
    const/4 v0, -1
    return v0
    .catch Ljava/lang/reflect/InvocationTargetException; {:try_throw .. :end_throw} :wrapped
    :wrapped
    move-exception v6
    invoke-virtual {v6}, Ljava/lang/reflect/InvocationTargetException;->getCause()Ljava/lang/Throwable;
    move-result-object v6
    instance-of v8, v6, Ljava/lang/IllegalStateException;
    add-int v7, v7, v8
    invoke-virtual {v0, v3}, Ljava/lang/Class;->getDeclaredConstructor([Ljava/lang/Class;)Ljava/lang/reflect/Constructor;
    move-result-object v1
    invoke-virtual {v1, v4}, Ljava/lang/reflect/Constructor;->newInstance([Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    const-string v1, "privateNumber"
    invoke-virtual {v0, v1}, Ljava/lang/Class;->getDeclaredField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v5
    invoke-virtual {v5}, Ljava/lang/reflect/Field;->trySetAccessible()Z
    move-result v2
    const/4 v8, 7
    invoke-virtual {v5, v6, v8}, Ljava/lang/reflect/Field;->setInt(Ljava/lang/Object;I)V
    invoke-virtual {v5, v6}, Ljava/lang/reflect/Field;->getLong(Ljava/lang/Object;)J
    move-result-wide v0
    long-to-int v8, v0
    add-int v7, v7, v8
    return v7
.end method

.method public categoryContent(Ljava/lang/String;Ljava/lang/String;ZLjava/util/HashMap;)Ljava/lang/String;
    .registers 11
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testView()Ljava/lang/String;
    move-result-object v0
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testCombinators()Ljava/lang/String;
    move-result-object v1
    invoke-direct {p0}, Lcom/github/catvod/spider/DynamicSpider;->testLookup()I
    move-result v2
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testThreads()I
    move-result v3
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testWait()I
    move-result v4
    add-int v3, v3, v4
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->viewEdges()Ljava/lang/String;
    move-result-object v4
    invoke-direct {p0}, Lcom/github/catvod/spider/DynamicSpider;->testReflection()I
    move-result v5
    invoke-custom/range {v0 .. v5}, result("result", (Ljava/lang/String;Ljava/lang/String;IILjava/lang/String;I)Ljava/lang/String;, "{\"view\":\"\u0001\",\"combinators\":\"\u0001\",\"lookup\":\u0001,\"threadResult\":\u0001,\"directView\":\"\u0001\",\"reflection\":\u0001}")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method private static $deserializeLambda$(Ljava/lang/invoke/SerializedLambda;)Ljava/lang/Object;
    .registers 6
    const/4 v0, 0
    invoke-virtual {p0, v0}, Ljava/lang/invoke/SerializedLambda;->getCapturedArg(I)Ljava/lang/Object;
    move-result-object v0
    check-cast v0, Ljava/lang/String;
    const/4 v1, 1
    invoke-virtual {p0, v1}, Ljava/lang/invoke/SerializedLambda;->getCapturedArg(I)Ljava/lang/Object;
    move-result-object v1
    check-cast v1, Ljava/lang/Long;
    invoke-virtual {v1}, Ljava/lang/Long;->longValue()J
    move-result-wide v1
    invoke-static {v0, v1, v2}, Lcom/github/catvod/spider/DynamicSpider;->serialLambdaFixture(Ljava/lang/String;J)Ljava/util/function/Function;
    move-result-object v0
    return-object v0
.end method

.method public static joinCaptured(Ljava/lang/String;JLjava/lang/String;)Ljava/lang/String;
    .registers 5
    invoke-custom {p0, p1, p2, p3}, result("result", (Ljava/lang/String;JLjava/lang/String;)Ljava/lang/String;, "\u0001-\u0001-\u0001")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public detailContent(Ljava/util/List;)Ljava/lang/String;
    .registers 8
    const-string v0, "capture"
    const-wide/16 v1, 37
    invoke-static {v0, v1, v2}, Lcom/github/catvod/spider/DynamicSpider;->serialLambdaFixture(Ljava/lang/String;J)Ljava/util/function/Function;
    move-result-object v0
    new-instance v1, Ljava/io/ByteArrayOutputStream;
    invoke-direct {v1}, Ljava/io/ByteArrayOutputStream;-><init>()V
    new-instance v2, Ljava/io/ObjectOutputStream;
    invoke-direct {v2, v1}, Ljava/io/ObjectOutputStream;-><init>(Ljava/io/OutputStream;)V
    const-string v3, "fixture"
    invoke-virtual {v2, v3}, Ljava/io/ObjectOutputStream;->writeObject(Ljava/lang/Object;)V
    invoke-virtual {v2, v0}, Ljava/io/ObjectOutputStream;->writeObject(Ljava/lang/Object;)V
    invoke-virtual {v2, v0}, Ljava/io/ObjectOutputStream;->writeObject(Ljava/lang/Object;)V
    const-string v3, "second"
    const-wide/16 v4, 5
    invoke-static {v3, v4, v5}, Lcom/github/catvod/spider/DynamicSpider;->serialLambdaFixture(Ljava/lang/String;J)Ljava/util/function/Function;
    move-result-object v3
    invoke-virtual {v2, v3}, Ljava/io/ObjectOutputStream;->writeObject(Ljava/lang/Object;)V
    invoke-virtual {v2}, Ljava/io/ObjectOutputStream;->reset()V
    invoke-virtual {v2, v0}, Ljava/io/ObjectOutputStream;->writeObject(Ljava/lang/Object;)V
    invoke-virtual {v2}, Ljava/io/ObjectOutputStream;->close()V
    invoke-virtual {v1}, Ljava/io/ByteArrayOutputStream;->toByteArray()[B
    move-result-object v1
    invoke-static {}, Ljava/util/Base64;->getEncoder()Ljava/util/Base64$Encoder;
    move-result-object v2
    invoke-virtual {v2, v1}, Ljava/util/Base64$Encoder;->encodeToString([B)Ljava/lang/String;
    move-result-object v1
    invoke-custom {v1}, result("result", (Ljava/lang/String;)Ljava/lang/String;, "{\"stream\":\"\u0001\"}")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Lfixture/lookup/LookupBase;-><init>()V
    return-void
.end method

.method public static join(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    .registers 3
    invoke-custom {p0, p1}, joinSite("join", (Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;, "\u0001-\u0001-\u0002", "constant")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public static bootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    .registers 5
    sget v0, Lcom/github/catvod/spider/DynamicSpider;->linked:I
    add-int/lit8 v0, v0, 1
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->linked:I
    const-method-handle v0, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->join(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    new-instance v1, Ljava/lang/invoke/ConstantCallSite;
    invoke-direct {v1, v0}, Ljava/lang/invoke/ConstantCallSite;-><init>(Ljava/lang/invoke/MethodHandle;)V
    return-object v1
.end method

.method public static wide(J)J
    .registers 2
    return-wide p0
.end method

.method public static badBootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    .registers 4
    sget v0, Lcom/github/catvod/spider/DynamicSpider;->failedLinks:I
    add-int/lit8 v0, v0, 1
    sput v0, Lcom/github/catvod/spider/DynamicSpider;->failedLinks:I
    const/4 v0, 0
    return-object v0
.end method

.method public searchContent(Ljava/lang/String;ZLjava/lang/String;)Ljava/lang/String;
    .registers 4
    invoke-custom {}, badSite("bad", ()Ljava/lang/String;)@Lcom/github/catvod/spider/DynamicSpider;->badBootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public liveContent(Ljava/lang/String;)Ljava/lang/String;
    .registers 13
    const-method-handle v0, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->wide(J)J
    const/16 v1, 17
    invoke-polymorphic/range {v0 .. v1}, Ljava/lang/invoke/MethodHandle;->invoke([Ljava/lang/Object;)Ljava/lang/Object;, (I)J
    move-result-wide v2
    const-method-handle v4, static-put@Lcom/github/catvod/spider/DynamicSpider;->field:J
    invoke-polymorphic {v4, v2, v3}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (J)V
    const-method-handle v4, static-get@Lcom/github/catvod/spider/DynamicSpider;->field:J
    invoke-polymorphic {v4}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, ()J
    move-result-wide v5
    sget v8, Lcom/github/catvod/spider/DynamicSpider;->linked:I
    const-method-type v9, (J)J
    instance-of v9, v9, Ljava/lang/invoke/MethodType;
    sget v7, Lcom/github/catvod/spider/DynamicSpider;->failedLinks:I
    invoke-custom {v5, v6, v8, v9, v7}, wideSite("wide", (JIZI)Ljava/lang/String;, "{\"wide\":\u0001,\"bootstrapCalls\":\u0001,\"methodType\":\u0001,\"failedLinks\":\u0001}")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v9
    return-object v9
.end method

.method public static firstTarget(Ljava/lang/String;)Ljava/lang/String;
    .registers 1
    return-object p0
.end method

.method public static nextTarget(Ljava/lang/String;)Ljava/lang/String;
    .registers 2
    const-string v0, "next"
    return-object v0
.end method

.method public static mutableBootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    .registers 5
    const-method-handle v0, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->firstTarget(Ljava/lang/String;)Ljava/lang/String;
    new-instance v1, Ljava/lang/invoke/MutableCallSite;
    invoke-direct {v1, v0}, Ljava/lang/invoke/MutableCallSite;-><init>(Ljava/lang/invoke/MethodHandle;)V
    sput-object v1, Lcom/github/catvod/spider/DynamicSpider;->mutable:Ljava/lang/invoke/MutableCallSite;
    return-object v1
.end method

.method private static callMutable(Ljava/lang/String;)Ljava/lang/String;
    .registers 2
    invoke-custom {p0}, mutableSite("mutable", (Ljava/lang/String;)Ljava/lang/String;)@Lcom/github/catvod/spider/DynamicSpider;->mutableBootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method private static testMutable()Ljava/lang/String;
    .registers 6
    const-string v0, "old"
    invoke-static {v0}, Lcom/github/catvod/spider/DynamicSpider;->callMutable(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    sget-object v2, Lcom/github/catvod/spider/DynamicSpider;->mutable:Ljava/lang/invoke/MutableCallSite;
    invoke-virtual {v2}, Ljava/lang/invoke/MutableCallSite;->dynamicInvoker()Ljava/lang/invoke/MethodHandle;
    move-result-object v3
    const-method-handle v4, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->nextTarget(Ljava/lang/String;)Ljava/lang/String;
    invoke-virtual {v2, v4}, Ljava/lang/invoke/MutableCallSite;->setTarget(Ljava/lang/invoke/MethodHandle;)V
    invoke-static {v0}, Lcom/github/catvod/spider/DynamicSpider;->callMutable(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v2
    invoke-polymorphic {v3, v0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/String;)Ljava/lang/String;
    move-result-object v3
    invoke-custom {v1, v2, v3}, result("result", (Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;, "\u0001/\u0001/\u0001")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method private static testVolatile()Ljava/lang/String;
    .registers 4
    const-method-type v0, (Ljava/lang/String;)Ljava/lang/String;
    new-instance v1, Ljava/lang/invoke/VolatileCallSite;
    invoke-direct {v1, v0}, Ljava/lang/invoke/VolatileCallSite;-><init>(Ljava/lang/invoke/MethodType;)V
    invoke-virtual {v1}, Ljava/lang/invoke/CallSite;->dynamicInvoker()Ljava/lang/invoke/MethodHandle;
    move-result-object v2
    const-method-handle v3, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->nextTarget(Ljava/lang/String;)Ljava/lang/String;
    invoke-virtual {v1, v3}, Ljava/lang/invoke/CallSite;->setTarget(Ljava/lang/invoke/MethodHandle;)V
    const-string v0, "ignored"
    invoke-polymorphic {v2, v0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/String;)Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method

.method private static testComposed()Ljava/lang/String;
    .registers 8
    invoke-static {}, Ljava/lang/invoke/MethodHandles;->lookup()Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v0
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    const-string v2, "join"
    const-method-type v3, (Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    invoke-virtual {v0, v1, v2, v3}, Ljava/lang/invoke/MethodHandles$Lookup;->findStatic(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/MethodHandle;
    move-result-object v0
    const-string v1, "bound"
    invoke-virtual {v0, v1}, Ljava/lang/invoke/MethodHandle;->bindTo(Ljava/lang/Object;)Ljava/lang/invoke/MethodHandle;
    move-result-object v2
    const-method-type v3, (Ljava/lang/Object;)Ljava/lang/Object;
    invoke-virtual {v2, v3}, Ljava/lang/invoke/MethodHandle;->asType(Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/MethodHandle;
    move-result-object v2
    invoke-polymorphic {v2, v1}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v4
    const-string v5, "inserted"
    filled-new-array {v5}, [Ljava/lang/Object;
    move-result-object v5
    const/4 v6, 1
    invoke-static {v0, v6, v5}, Ljava/lang/invoke/MethodHandles;->insertArguments(Ljava/lang/invoke/MethodHandle;I[Ljava/lang/Object;)Ljava/lang/invoke/MethodHandle;
    move-result-object v5
    invoke-static {v5, v5}, Ljava/lang/invoke/MethodHandles;->filterReturnValue(Ljava/lang/invoke/MethodHandle;Ljava/lang/invoke/MethodHandle;)Ljava/lang/invoke/MethodHandle;
    move-result-object v5
    invoke-polymorphic {v5, v1}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/String;)Ljava/lang/String;
    move-result-object v5
    invoke-custom {v4, v5}, result("result", (Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/String;, "\u0001/\u0001")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method private testVarHandles()Ljava/lang/String;
    .registers 12
    invoke-static {}, Ljava/lang/invoke/MethodHandles;->lookup()Ljava/lang/invoke/MethodHandles$Lookup;
    move-result-object v0
    const-class v1, Lcom/github/catvod/spider/DynamicSpider;
    sget-object v2, Ljava/lang/Integer;->TYPE:Ljava/lang/Class;
    const-string v3, "number"
    invoke-virtual {v0, v1, v3, v2}, Ljava/lang/invoke/MethodHandles$Lookup;->findStaticVarHandle(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/VarHandle;
    move-result-object v3
    const/4 v4, 4
    invoke-polymorphic {v3, v4}, Ljava/lang/invoke/VarHandle;->setRelease([Ljava/lang/Object;)V, (I)V
    const/4 v5, 3
    invoke-polymorphic {v3, v5}, Ljava/lang/invoke/VarHandle;->getAndAdd([Ljava/lang/Object;)Ljava/lang/Object;, (I)I
    move-result v5
    sget v6, Lcom/github/catvod/spider/DynamicSpider;->number:I
    const-string v3, "counter"
    invoke-virtual {v0, v1, v3, v2}, Ljava/lang/invoke/MethodHandles$Lookup;->findVarHandle(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/invoke/VarHandle;
    move-result-object v3
    const/4 v7, 0
    invoke-polymorphic {v3, p0, v7, v4}, Ljava/lang/invoke/VarHandle;->compareAndSet([Ljava/lang/Object;)Z, (Lcom/github/catvod/spider/DynamicSpider;II)Z
    move-result v8
    iget v9, p0, Lcom/github/catvod/spider/DynamicSpider;->counter:I
    const-class v0, [I
    invoke-static {v0}, Ljava/lang/invoke/MethodHandles;->arrayElementVarHandle(Ljava/lang/Class;)Ljava/lang/invoke/VarHandle;
    move-result-object v0
    const/4 v1, 1
    new-array v1, v1, [I
    const/4 v2, 0
    const/4 v3, 0
    invoke-polymorphic/range {v0 .. v4}, Ljava/lang/invoke/VarHandle;->compareAndExchange([Ljava/lang/Object;)Ljava/lang/Object;, ([IIII)I
    move-result v10
    aget v10, v1, v7
    invoke-custom {v5, v6, v8, v9, v10}, result("result", (IIZII)Ljava/lang/String;, "\u0001/\u0001/\u0001/\u0001/\u0001")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public playerContent(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;
    .registers 12
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testMutable()Ljava/lang/String;
    move-result-object v0
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testComposed()Ljava/lang/String;
    move-result-object v1
    invoke-direct {p0}, Lcom/github/catvod/spider/DynamicSpider;->testVarHandles()Ljava/lang/String;
    move-result-object v2
    const-string v3, "alt"
    invoke-static {v3}, Lcom/github/catvod/spider/DynamicSpider;->altLambdaFixture(Ljava/lang/String;)Ljava/util/function/Function;
    move-result-object v4
    instance-of v5, v4, Lcom/github/catvod/spider/Bridge;
    instance-of v6, v4, Ljava/io/Serializable;
    check-cast v4, Lcom/github/catvod/spider/Bridge;
    invoke-interface {v4, v3}, Lcom/github/catvod/spider/Bridge;->apply(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v4
    invoke-static {}, Lcom/github/catvod/spider/DynamicSpider;->testVolatile()Ljava/lang/String;
    move-result-object v7
    invoke-custom/range {v0 .. v7}, result("result", (Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZZLjava/lang/String;)Ljava/lang/String;, "{\"mutable\":\"\u0001\",\"composed\":\"\u0001\",\"var\":\"\u0001\",\"input\":\"\u0001\",\"lambda\":\"\u0001\",\"marker\":\u0001,\"serializable\":\u0001,\"volatile\":\"\u0001\"}")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v0
    return-object v0
.end method

.method public homeVideoContent()Ljava/lang/String;
    .registers 4
    const-method-handle v0, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->wide(J)J
    const/16 v1, 17
    invoke-polymorphic {v0, v1}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (I)J
    const-string v2, "{}"
    return-object v2
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 12
    const-string v0, "alpha"
    const-string v1, "beta"
    invoke-custom/range {v0 .. v1}, customSite("custom", (Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;)@Lcom/github/catvod/spider/DynamicSpider;->bootstrap(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    move-result-object v2
    const-method-handle v3, invoke-static@Lcom/github/catvod/spider/DynamicSpider;->join(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    invoke-polymorphic {v3, v1, v0}, Ljava/lang/invoke/MethodHandle;->invokeExact([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;
    move-result-object v4
    move-object v7, v3
    move-object v8, v4
    move-object v9, v1
    invoke-polymorphic/range {v7 .. v9}, Ljava/lang/invoke/MethodHandle;->invoke([Ljava/lang/Object;)Ljava/lang/Object;, (Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v5
    check-cast v5, Ljava/lang/String;
    invoke-static {v0}, Lcom/github/catvod/spider/DynamicSpider;->lambdaFixture(Ljava/lang/String;)Ljava/util/function/Function;
    move-result-object v6
    invoke-interface {v6, v1}, Ljava/util/function/Function;->apply(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    check-cast v6, Ljava/lang/String;
    invoke-custom {v2, v4, v5, v6}, resultSite("result", (Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;, "{\"custom\":\"\u0001\",\"exact\":\"\u0001\",\"invoke\":\"\u0001\",\"lambda\":\"\u0001\"}")@Ljava/lang/invoke/StringConcatFactory;->makeConcatWithConstants(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite;
    move-result-object v7
    invoke-custom/range {v7 .. v7}, plainSite("plain", (Ljava/lang/String;)Ljava/lang/String;)@Ljava/lang/invoke/StringConcatFactory;->makeConcat(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;
    move-result-object v8
    return-object v8
.end method
