.class public Lcom/github/catvod/spider/AndroidStartupDelaySpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;
.field private delay:J
.field private ready:Z

.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .locals 3
    const-string v0, "/long"
    invoke-virtual {p2,v0}, Ljava/lang/String;->endsWith(Ljava/lang/String;)Z
    move-result v0
    const-wide/16 v1, 6000
    if-eqz v0, :start
    const-wide/16 v1, 30000
    :start
    iput-wide v1,p0,Lcom/github/catvod/spider/AndroidStartupDelaySpider;->delay:J
    new-instance v0, Ljava/lang/Thread;
    invoke-direct {v0,p0}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v0}, Ljava/lang/Thread;->start()V
    return-void
.end method

.method public run()V
    .locals 2
    iget-wide v0,p0,Lcom/github/catvod/spider/AndroidStartupDelaySpider;->delay:J
    invoke-static {v0,v1}, Landroid/os/SystemClock;->sleep(J)V
    const/4 v0, 0x1
    iput-boolean v0,p0,Lcom/github/catvod/spider/AndroidStartupDelaySpider;->ready:Z
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .locals 1
    iget-boolean v0,p0,Lcom/github/catvod/spider/AndroidStartupDelaySpider;->ready:Z
    if-eqz v0, :missing
    const-string v0, "{\"ready\":true}"
    return-object v0
    :missing
    const-string v0, "{\"ready\":false}"
    return-object v0
.end method
