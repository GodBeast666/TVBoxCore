.class public Lcom/github/catvod/spider/SocketWorkerProbe;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;
.field listener:Ljava/net/ServerSocket;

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
    .registers 4
    new-instance v0, Ljava/net/ServerSocket;
    const/4 v1, 0
    invoke-direct {v0,v1}, Ljava/net/ServerSocket;-><init>(I)V
    iput-object v0,p0,Lcom/github/catvod/spider/SocketWorkerProbe;->listener:Ljava/net/ServerSocket;
    new-instance v1, Ljava/lang/Thread;
    invoke-direct {v1,p0}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    invoke-virtual {v1}, Ljava/lang/Thread;->start()V
    const-string v0, "true"
    return-object v0
.end method

.method public run()V
    .registers 4
    iget-object v0,p0,Lcom/github/catvod/spider/SocketWorkerProbe;->listener:Ljava/net/ServerSocket;
  :start
    invoke-virtual {v0}, Ljava/net/ServerSocket;->accept()Ljava/net/Socket;
  :end
    .catch Ljava/io/InterruptedIOException; { :start .. :end } :cancelled
    return-void
  :cancelled
    move-exception v1
    invoke-virtual {v0}, Ljava/net/ServerSocket;->close()V
    return-void
.end method
