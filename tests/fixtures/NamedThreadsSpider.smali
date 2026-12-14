.class public final Lcom/github/catvod/spider/NamedThreadsSpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;
.implements Ljava/util/function/Supplier;

.implements Ljava/util/function/Predicate;
.implements Ljava/util/function/Function;
.implements Ljava/util/Comparator;

.field private calls:I
.field private mapped:I

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 9
    move-object v2, p0
    const/4 v1, 0x0
    const-string v3, "named-worker"
    new-instance v0, Ljava/lang/Thread;
    invoke-direct {v0, v2, v3}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;Ljava/lang/String;)V
    invoke-virtual {v0}, Ljava/lang/Thread;->run()V
    new-instance v0, Ljava/lang/Thread;
    invoke-direct {v0, v1, v2, v3}, Ljava/lang/Thread;-><init>(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;)V
    invoke-virtual {v0}, Ljava/lang/Thread;->run()V
    new-instance v0, Ljava/lang/Thread;
    const-wide v4, 0x400000000L
    invoke-direct/range {v0 .. v5}, Ljava/lang/Thread;-><init>(Ljava/lang/ThreadGroup;Ljava/lang/Runnable;Ljava/lang/String;J)V
    invoke-virtual {v0}, Ljava/lang/Thread;->run()V
    return-void
.end method

.method public run()V
    .registers 2
    iget v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->calls:I
    add-int/lit8 v0, v0, 0x1
    iput v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->calls:I
    return-void
.end method

.method public get()Ljava/lang/Object;
    .registers 2
    const-string v0, "seed"
    return-object v0
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 4
    invoke-static {p0}, Ljava/lang/ThreadLocal;->withInitial(Ljava/util/function/Supplier;)Ljava/lang/ThreadLocal;
    move-result-object v0
    check-cast v0, Ljava/lang/ThreadLocal;
    invoke-virtual {v0}, Ljava/lang/ThreadLocal;->get()Ljava/lang/Object;
    move-result-object v0
    const-string v1, "seed"
    invoke-virtual {v1,v0}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :fail
    iget v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->calls:I
    const/4 v1, 0x3
    if-ne v0, v1, :fail
    invoke-direct {p0}, Lcom/github/catvod/spider/NamedThreadsSpider;->testStream()Z
    move-result v0
    if-eqz v0, :fail
    invoke-direct {p0}, Lcom/github/catvod/spider/NamedThreadsSpider;->testSort()Z
    move-result v0
    if-eqz v0, :fail
    const-string v0, "{\"calls\":3}"
    return-object v0
    :fail
    const-string v0, "{}"
    return-object v0
.end method

.method private testStream()Z
    .registers 7
    new-instance v0, Ljava/util/ArrayList;
    invoke-direct {v0}, Ljava/util/ArrayList;-><init>()V
    const-string v1, "skip"
    invoke-virtual {v0,v1}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    const-string v1, "keep"
    invoke-virtual {v0,v1}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    invoke-virtual {v0,v1}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    invoke-virtual {v0}, Ljava/util/ArrayList;->iterator()Ljava/util/Iterator;
    move-result-object v0
    const/4 v1, 0
    invoke-static {v0,v1}, Ljava/util/Spliterators;->spliteratorUnknownSize(Ljava/util/Iterator;I)Ljava/util/Spliterator;
    move-result-object v0
    invoke-static {v0,v1}, Ljava/util/stream/StreamSupport;->stream(Ljava/util/Spliterator;Z)Ljava/util/stream/Stream;
    move-result-object v0
    invoke-interface {v0,p0}, Ljava/util/stream/Stream;->filter(Ljava/util/function/Predicate;)Ljava/util/stream/Stream;
    move-result-object v0
    invoke-interface {v0,p0}, Ljava/util/stream/Stream;->map(Ljava/util/function/Function;)Ljava/util/stream/Stream;
    move-result-object v0
    iget v1, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->mapped:I
    if-nez v1, :failed
    invoke-interface {v0}, Ljava/util/stream/Stream;->findFirst()Ljava/util/Optional;
    move-result-object v0
    const/4 v1, 0
    invoke-virtual {v0,v1}, Ljava/util/Optional;->orElse(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v0
    const-string v2, "mapped"
    invoke-virtual {v2,v0}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :failed
    iget v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->mapped:I
    const/4 v2, 1
    if-ne v0,v2,:failed
    return v2
    :failed
    const/4 v0, 0
    return v0
.end method

.method public test(Ljava/lang/Object;)Z
    .registers 3
    const-string v0, "keep"
    invoke-virtual {v0,p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    return v0
.end method

.method public apply(Ljava/lang/Object;)Ljava/lang/Object;
    .registers 3
    iget v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->mapped:I
    add-int/lit8 v0, v0, 0x1
    iput v0, p0, Lcom/github/catvod/spider/NamedThreadsSpider;->mapped:I
    const-string v0, "mapped"
    return-object v0
.end method

.method public compare(Ljava/lang/Object;Ljava/lang/Object;)I
    .registers 5
    check-cast p1, Ljava/lang/String;
    check-cast p2, Ljava/lang/String;
    invoke-virtual {p1}, Ljava/lang/String;->length()I
    move-result v0
    invoke-virtual {p2}, Ljava/lang/String;->length()I
    move-result v1
    sub-int/2addr v0, v1
    return v0
.end method

.method private testSort()Z
    .registers 6
    new-instance v0, Ljava/util/ArrayList;
    invoke-direct {v0}, Ljava/util/ArrayList;-><init>()V
    const-string v1, "aa"
    const-string v2, "b"
    invoke-virtual {v0,v1}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    invoke-virtual {v0,v2}, Ljava/util/ArrayList;->add(Ljava/lang/Object;)Z
    invoke-virtual {v0,p0}, Ljava/util/ArrayList;->sort(Ljava/util/Comparator;)V
    const/4 v3, 0x0
    invoke-virtual {v0,v3}, Ljava/util/ArrayList;->get(I)Ljava/lang/Object;
    move-result-object v4
    invoke-virtual {v2,v4}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v4
    if-eqz v4, :failed
    invoke-static {}, Ljava/util/Collections;->reverseOrder()Ljava/util/Comparator;
    move-result-object v4
    invoke-static {v0}, Ljava/util/Collections;->sort(Ljava/util/List;)V
    invoke-virtual {v0,v4}, Ljava/util/ArrayList;->sort(Ljava/util/Comparator;)V
    invoke-virtual {v0,v3}, Ljava/util/ArrayList;->get(I)Ljava/lang/Object;
    move-result-object v4
    invoke-virtual {v2,v4}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v4
    return v4
    :failed
    return v3
.end method
