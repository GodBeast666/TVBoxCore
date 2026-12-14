.class public final Lcom/github/catvod/spider/UrlConnectionSpider;
.super Ljava/lang/Object;
.field private endpoint:Ljava/lang/String;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 3
    iput-object p2, p0, Lcom/github/catvod/spider/UrlConnectionSpider;->endpoint:Ljava/lang/String;
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 9
    iget-object v1, p0, Lcom/github/catvod/spider/UrlConnectionSpider;->endpoint:Ljava/lang/String;
    new-instance v0, Ljava/net/URL;
    invoke-direct {v0,v1}, Ljava/net/URL;-><init>(Ljava/lang/String;)V
    invoke-virtual {v0}, Ljava/net/URL;->openConnection()Ljava/net/URLConnection;
    move-result-object v0
    check-cast v0, Ljava/net/HttpURLConnection;
    const-string v1, "POST"
    invoke-virtual {v0,v1}, Ljava/net/HttpURLConnection;->setRequestMethod(Ljava/lang/String;)V
    const/4 v1, 1
    invoke-virtual {v0,v1}, Ljava/net/URLConnection;->setDoOutput(Z)V
    const-string v1, "X-Fixture"
    const-string v2, "native"
    invoke-virtual {v0,v1,v2}, Ljava/net/URLConnection;->setRequestProperty(Ljava/lang/String;Ljava/lang/String;)V
    invoke-virtual {v0}, Ljava/net/URLConnection;->getOutputStream()Ljava/io/OutputStream;
    move-result-object v1
    const/4 v2, 3
    new-array v2,v2,[B
    fill-array-data v2,:data
    invoke-virtual {v1,v2}, Ljava/io/OutputStream;->write([B)V
    invoke-virtual {v1}, Ljava/io/OutputStream;->flush()V
    invoke-virtual {v1}, Ljava/io/OutputStream;->close()V
    invoke-virtual {v0}, Ljava/net/HttpURLConnection;->getResponseCode()I
    move-result v1
    const/16 v2, 200
    if-ne v1,v2,:fail
    invoke-virtual {v0}, Ljava/net/URLConnection;->getInputStream()Ljava/io/InputStream;
    move-result-object v1
    const/16 v2, 11
    new-array v4,v2,[B
    invoke-virtual {v1,v4}, Ljava/io/InputStream;->read([B)I
    move-result v3
    if-ne v2,v3,:fail
    invoke-virtual {v1,v4}, Ljava/io/InputStream;->read([B)I
    move-result v3
    const/4 v2, -1
    if-ne v3,v2,:fail
    invoke-virtual {v0}, Ljava/net/HttpURLConnection;->disconnect()V
    new-instance v0, Ljava/lang/String;
    invoke-direct {v0,v4}, Ljava/lang/String;-><init>([B)V
    return-object v0
    :fail
    const-string v0, "{}"
    return-object v0
    :data
    .array-data 1
      0x41t
      0x0t
      0xfft
    .end array-data
.end method
