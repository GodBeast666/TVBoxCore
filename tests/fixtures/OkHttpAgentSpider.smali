.class public Lcom/github/catvod/spider/OkHttpAgentSpider;
.super Ljava/lang/Object;
.field private endpoint:Ljava/lang/String;

.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .locals 0
    iput-object p2, p0, Lcom/github/catvod/spider/OkHttpAgentSpider;->endpoint:Ljava/lang/String;
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .locals 4
    new-instance v0, Lokhttp3/OkHttpClient$Builder;
    invoke-direct {v0}, Lokhttp3/OkHttpClient$Builder;-><init>()V
    invoke-virtual {v0}, Lokhttp3/OkHttpClient$Builder;->build()Lokhttp3/OkHttpClient;
    move-result-object v0
    new-instance v1, Lokhttp3/Request$Builder;
    invoke-direct {v1}, Lokhttp3/Request$Builder;-><init>()V
    iget-object v2, p0, Lcom/github/catvod/spider/OkHttpAgentSpider;->endpoint:Ljava/lang/String;
    invoke-virtual {v1,v2}, Lokhttp3/Request$Builder;->url(Ljava/lang/String;)Lokhttp3/Request$Builder;
    const-string v3, "/explicit"
    invoke-virtual {v2,v3}, Ljava/lang/String;->endsWith(Ljava/lang/String;)Z
    move-result v2
    if-eqz v2, :request
    const-string v2, "uSeR-aGeNt"
    const-string v3, "fixture-explicit-agent"
    invoke-virtual {v1,v2,v3}, Lokhttp3/Request$Builder;->header(Ljava/lang/String;Ljava/lang/String;)Lokhttp3/Request$Builder;
    :request
    invoke-virtual {v1}, Lokhttp3/Request$Builder;->build()Lokhttp3/Request;
    move-result-object v1
    invoke-virtual {v0,v1}, Lokhttp3/OkHttpClient;->newCall(Lokhttp3/Request;)Lokhttp3/Call;
    move-result-object v0
    invoke-interface {v0}, Lokhttp3/Call;->execute()Lokhttp3/Response;
    move-result-object v0
    iget-object v2, p0, Lcom/github/catvod/spider/OkHttpAgentSpider;->endpoint:Ljava/lang/String;
    const-string v3, "/response"
    invoke-virtual {v2,v3}, Ljava/lang/String;->endsWith(Ljava/lang/String;)Z
    move-result v3
    if-eqz v3, :response_body
    invoke-virtual {v0}, Lokhttp3/Response;->request()Lokhttp3/Request;
    move-result-object v1
    invoke-virtual {v1}, Lokhttp3/Request;->url()Lokhttp3/HttpUrl;
    move-result-object v1
    invoke-virtual {v1}, Lokhttp3/HttpUrl;->toString()Ljava/lang/String;
    move-result-object v1
    invoke-virtual {v2,v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-eqz v1, :response_fail
    const-string v1, "x-fixture"
    invoke-virtual {v0,v1}, Lokhttp3/Response;->headers(Ljava/lang/String;)Ljava/util/List;
    move-result-object v1
    invoke-interface {v1}, Ljava/util/List;->size()I
    move-result v1
    const/4 v2, 0x2
    if-ne v1,v2, :response_fail
    const-string v0, "[true]"
    return-object v0
  :response_fail
    const-string v0, "[false]"
    return-object v0
  :response_body
    invoke-virtual {v0}, Lokhttp3/Response;->body()Lokhttp3/ResponseBody;
    move-result-object v0
    invoke-virtual {v0}, Lokhttp3/ResponseBody;->string()Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method
