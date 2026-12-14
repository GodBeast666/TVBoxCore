.class public Lcom/github/catvod/spider/PhaseTimeoutSpider;
.super Ljava/lang/Object;
.field private base:Ljava/lang/String;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 3
    iput-object p2, p0, Lcom/github/catvod/spider/PhaseTimeoutSpider;->base:Ljava/lang/String;
    return-void
.end method

.method private fetch(J)I
    .registers 9
    sget-object v0, Ljava/util/concurrent/TimeUnit;->MILLISECONDS:Ljava/util/concurrent/TimeUnit;
    new-instance v1, Lokhttp3/OkHttpClient$Builder;
    invoke-direct {v1}, Lokhttp3/OkHttpClient$Builder;-><init>()V
    invoke-virtual {v1,p1,p2,v0}, Lokhttp3/OkHttpClient$Builder;->readTimeout(JLjava/util/concurrent/TimeUnit;)Lokhttp3/OkHttpClient$Builder;
    invoke-virtual {v1}, Lokhttp3/OkHttpClient$Builder;->build()Lokhttp3/OkHttpClient;
    move-result-object v2
    new-instance v3, Lokhttp3/Request$Builder;
    invoke-direct {v3}, Lokhttp3/Request$Builder;-><init>()V
    iget-object v4, p0, Lcom/github/catvod/spider/PhaseTimeoutSpider;->base:Ljava/lang/String;
    invoke-virtual {v3,v4}, Lokhttp3/Request$Builder;->url(Ljava/lang/String;)Lokhttp3/Request$Builder;
    invoke-virtual {v3}, Lokhttp3/Request$Builder;->build()Lokhttp3/Request;
    move-result-object v4
    invoke-virtual {v2,v4}, Lokhttp3/OkHttpClient;->newCall(Lokhttp3/Request;)Lokhttp3/Call;
    move-result-object v5
    :start
    invoke-interface {v5}, Lokhttp3/Call;->execute()Lokhttp3/Response;
    move-result-object v4
    :end
    invoke-virtual {v4}, Lokhttp3/Response;->code()I
    move-result v0
    return v0
    .catch Ljava/net/SocketTimeoutException; {:start .. :end} :failed
    :failed
    move-exception v1
    const/4 v0, -1
    return v0
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 6
    const-wide/16 v0, 60
    invoke-direct {p0,v0,v1}, Lcom/github/catvod/spider/PhaseTimeoutSpider;->fetch(J)I
    move-result v2
    const-wide/16 v0, 480
    invoke-direct {p0,v0,v1}, Lcom/github/catvod/spider/PhaseTimeoutSpider;->fetch(J)I
    move-result v0
    const/16 v1, 200
    if-ne v0, v1, :fail
    if-eq v2, v1, :legacy
    const/4 v1, -1
    if-ne v2, v1, :fail
    const-string v0, "{\"result\":\"scoped timeout\"}"
    return-object v0
    :legacy
    const-string v0, "{\"result\":\"ignored timeout\"}"
    return-object v0
    :fail
    const-string v0, "{\"result\":\"unexpected\"}"
    return-object v0
.end method
