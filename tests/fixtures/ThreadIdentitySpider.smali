.class public Lcom/github/catvod/spider/ThreadIdentitySpider;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;
.field private caller:Ljava/lang/Thread;
.field private worker:Ljava/lang/Thread;
.field private valid:Z

.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .locals 1
    invoke-static {}, Ljava/lang/Thread;->currentThread()Ljava/lang/Thread;
    move-result-object v0
    invoke-virtual {v0}, Ljava/lang/Thread;->isInterrupted()Z
    iput-object v0,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->caller:Ljava/lang/Thread;
    return-void
.end method

.method public run()V
    .locals 2
    invoke-static {}, Ljava/lang/Thread;->currentThread()Ljava/lang/Thread;
    move-result-object v0
    iget-object v1,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->worker:Ljava/lang/Thread;
    if-ne v0,v1,:end
    invoke-virtual {v0}, Ljava/lang/Thread;->isInterrupted()Z
    move-result v0
    if-nez v0,:end
    const/4 v0,0x1
    iput-boolean v0,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->valid:Z
    :end
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .locals 2
    invoke-static {}, Ljava/lang/Thread;->currentThread()Ljava/lang/Thread;
    move-result-object v0
    iget-object v1,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->caller:Ljava/lang/Thread;
    if-ne v0,v1,:fail
    invoke-virtual {v0}, Ljava/lang/Thread;->isAlive()Z
    move-result v0
    if-eqz v0,:fail
    new-instance v0,Ljava/lang/Thread;
    invoke-direct {v0,p0},Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    iput-object v0,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->worker:Ljava/lang/Thread;
    invoke-virtual {v0},Ljava/lang/Thread;->start()V
    invoke-virtual {v0},Ljava/lang/Thread;->join()V
    iget-boolean v1,p0,Lcom/github/catvod/spider/ThreadIdentitySpider;->valid:Z
    if-eqz v1,:fail
    invoke-virtual {v0},Ljava/lang/Thread;->isAlive()Z
    move-result v1
    if-nez v1,:fail
    const-string v0,"{\"thread_identity\":true}"
    return-object v0
    :fail
    const-string v0,"{\"thread_identity\":false}"
    return-object v0
.end method
