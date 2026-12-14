.class public Lcom/github/catvod/spider/RuntimeMethods;
.super Lcom/github/catvod/crawler/Spider;

.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Lcom/github/catvod/crawler/Spider;-><init>()V
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .locals 5
    const-string v0, "lock"
    const-string v1, "lo"
    const-string v2, "ck"
    invoke-virtual {v1, v2}, Ljava/lang/String;->concat(Ljava/lang/String;)Ljava/lang/String;
    move-result-object v1
    if-eq v0, v1, :identity
    invoke-virtual {v1}, Ljava/lang/String;->intern()Ljava/lang/String;
    move-result-object v2
    if-ne v0, v2, :identity
    monitor-enter v0
    monitor-enter v2
    invoke-virtual {v2}, Ljava/lang/Object;->notifyAll()V
    const-wide/16 v3, 0x1
    invoke-virtual {v0, v3, v4}, Ljava/lang/Object;->wait(J)V
    monitor-exit v2
  :try_other
    invoke-virtual {v1}, Ljava/lang/Object;->notify()V
  :end_other
    .catch Ljava/lang/IllegalMonitorStateException; {:try_other .. :end_other} :distinct
    monitor-exit v0
    goto :identity
  :distinct
    move-exception v3
    monitor-exit v0
    const/4 v1, 0x0
  :try_null
    monitor-enter v1
  :end_null
    .catch Ljava/lang/NullPointerException; {:try_null .. :end_null} :null_ok
  :identity
    const-string v0, "string identity or monitor"
    return-object v0
  :null_ok
    move-exception v3
    const-wide v0, 0x4000000000000000L
    invoke-static {v0, v1}, Ljava/lang/Math;->log(D)D
    move-result-wide v0
    const-wide v2, 0x3fe62e42fefa39efL
    cmpl-double v4, v0, v2
    if-nez v4, :math
    const-wide v0, 0x0L
    invoke-static {v0, v1}, Ljava/lang/Math;->log(D)D
    move-result-wide v0
    const-wide v2, -0x10000000000000L
    cmpl-double v4, v0, v2
    if-nez v4, :math
    const/4 v0, -0x1
    int-to-double v0, v0
    invoke-static {v0, v1}, Ljava/lang/Math;->log(D)D
    move-result-wide v0
    cmpl-double v4, v0, v0
    if-gez v4, :math
    cmpg-double v4, v0, v0
    if-lez v4, :math
    const v0, 0x3fc00000
    add-float v1, v0, v0
    float-to-int v1, v1
    const/4 v2, 0x3
    if-ne v1, v2, :math
    sget-object v0, Ljava/util/Locale;->ROOT:Ljava/util/Locale;
    if-eqz v0, :locale
    invoke-virtual {v0}, Ljava/util/Locale;->toLanguageTag()Ljava/lang/String;
    move-result-object v1
    const-string v2, "und"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :locale
    new-instance v0, Ljava/net/URL;
    const-string v1, "https://example.invalid:8443/a+b%2Fc?q=/#frag"
    invoke-direct {v0, v1}, Ljava/net/URL;-><init>(Ljava/lang/String;)V
    invoke-virtual {v0}, Ljava/net/URL;->getPath()Ljava/lang/String;
    move-result-object v1
    const-string v2, "/a+b%2Fc"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :url
    invoke-static {}, Ljava/net/InetAddress;->getLocalHost()Ljava/net/InetAddress;
    move-result-object v0
    if-eqz v0, :address
    invoke-virtual {v0}, Ljava/net/InetAddress;->getHostAddress()Ljava/lang/String;
    move-result-object v1
    invoke-virtual {v1}, Ljava/lang/String;->length()I
    move-result v2
    if-lez v2, :address
    new-instance v0, Lorg/json/JSONObject;
    const-string v1, "{\"code\":21005,\"a.b\":[true,23,null,[],{}],\"data2\":{}}"
    invoke-direct {v0, v1}, Lorg/json/JSONObject;-><init>(Ljava/lang/String;)V
    const-string v1, "data"
    invoke-virtual {v0, v1}, Lorg/json/JSONObject;->optJSONObject(Ljava/lang/String;)Lorg/json/JSONObject;
    move-result-object v2
    if-nez v2, :json_error
  :missing_data
    invoke-virtual {v0, v1}, Lorg/json/JSONObject;->getJSONObject(Ljava/lang/String;)Lorg/json/JSONObject;
  :end_missing_data
    .catch Lorg/json/JSONException; {:missing_data .. :end_missing_data} :missing_ok
    goto :json_error
  :missing_ok
    move-exception v3
    const-string v1, "a.b"
    invoke-virtual {v0, v1}, Lorg/json/JSONObject;->getJSONArray(Ljava/lang/String;)Lorg/json/JSONArray;
    move-result-object v2
    const/4 v1, 0x1
    invoke-virtual {v2, v1}, Lorg/json/JSONArray;->get(I)Ljava/lang/Object;
    move-result-object v3
    instance-of v3, v3, Ljava/lang/Integer;
    if-eqz v3, :json_error
    const/4 v1, 0x4
  :wrong_child
    invoke-virtual {v2, v1}, Lorg/json/JSONArray;->getJSONArray(I)Lorg/json/JSONArray;
  :end_wrong_child
    .catch Lorg/json/JSONException; {:wrong_child .. :end_wrong_child} :json_ok
  :json_error
    const-string v0, "JSON child type or exception"
    return-object v0
  :json_ok
    move-exception v3
    const-string v0, "ok"
    return-object v0
  :math
    const-string v0, "Math.log"
    return-object v0
  :locale
    const-string v0, "Locale.ROOT"
    return-object v0
  :url
    const-string v0, "URL.getPath"
    return-object v0
  :address
    const-string v0, "InetAddress.getLocalHost"
    return-object v0
.end method

.method public detailContent(Ljava/util/List;)Ljava/lang/String;
    .locals 1
    const-string v0, "{\"list\":[{\"vod_play_from\":\"夸克原畫#01$$$夸克普画#01$$$夸克普画#02\",\"vod_play_url\":\"1$a#2$b#3$c#4$d#5$e$$$2$b#1$a#9$c#4$d#4$d$$$5$e\"}]}"
    return-object v0
.end method

.method public playerContent(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;
    .locals 2
    const-string v0, "missing-data"
    invoke-virtual {v0, p2}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :normal_player
    new-instance v0, Lorg/json/JSONObject;
    const-string v1, "{\"status\":400,\"code\":21005}"
    invoke-direct {v0, v1}, Lorg/json/JSONObject;-><init>(Ljava/lang/String;)V
    const-string v1, "data"
  :read_streams
    invoke-virtual {v0, v1}, Lorg/json/JSONObject;->getJSONObject(Ljava/lang/String;)Lorg/json/JSONObject;
  :end_read_streams
    .catch Lorg/json/JSONException; {:read_streams .. :end_read_streams} :no_streams
    const-string v0, "expected JSONException"
    return-object v0
  :no_streams
    move-exception v1
    const-string v0, "夸克普画#01"
    invoke-virtual {v0, p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-nez v0, :blank
    const-string v0, "{\"url\":\"https://example.invalid/original\",\"parse\":0,\"jx\":0}"
    return-object v0
  :normal_player
    const-string v0, "夸克普画#01"
    invoke-virtual {v0, p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-nez v0, :preview
    const-string v0, "b"
    invoke-virtual {v0, p2}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :blank
    invoke-static {}, Lcom/github/catvod/spider/RuntimeMethods;->unbound()V
  :blank
    const-string v0, "{\"url\":\"\",\"parse\":0,\"jx\":0}"
    return-object v0
  :preview
    invoke-interface {p3}, Ljava/util/List;->size()I
    move-result v0
    const/4 v1, 2
    if-ne v0, v1, :blank
    const-string v0, "{\"url\":\"https://example.invalid/file\",\"header\":{\"Referer\":\"https://example.invalid/\"}}"
    return-object v0
.end method

.method public static native unbound()V
.end method
