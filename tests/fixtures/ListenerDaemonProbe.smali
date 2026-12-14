.class public Lcom/github/catvod/spider/ListenerDaemonProbe;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;
.field listener:Ljava/net/ServerSocket;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .registers 6
    invoke-static {p2}, Ljava/lang/Integer;->parseInt(Ljava/lang/String;)I
    move-result v1
    new-instance v0, Ljava/net/ServerSocket;
    invoke-direct {v0,v1}, Ljava/net/ServerSocket;-><init>(I)V
    iput-object v0,p0,Lcom/github/catvod/spider/ListenerDaemonProbe;->listener:Ljava/net/ServerSocket;
    new-instance v0, Ljava/lang/Thread;
    invoke-direct {v0,p0}, Ljava/lang/Thread;-><init>(Ljava/lang/Runnable;)V
    const/4 v1, 1
    invoke-virtual {v0,v1}, Ljava/lang/Thread;->setDaemon(Z)V
    invoke-virtual {v0}, Ljava/lang/Thread;->start()V
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .registers 3
    iget-object v0,p0,Lcom/github/catvod/spider/ListenerDaemonProbe;->listener:Ljava/net/ServerSocket;
    invoke-virtual {v0}, Ljava/net/ServerSocket;->getLocalPort()I
    move-result v0
    invoke-static {v0}, Ljava/lang/Integer;->toString(I)Ljava/lang/String;
    move-result-object v0
    return-object v0
.end method

.method public run()V
    .registers 4
    iget-object v0,p0,Lcom/github/catvod/spider/ListenerDaemonProbe;->listener:Ljava/net/ServerSocket;
  :start
    invoke-virtual {v0}, Ljava/net/ServerSocket;->accept()Ljava/net/Socket;
    move-result-object v1
    invoke-virtual {v1}, Ljava/net/Socket;->getInputStream()Ljava/io/InputStream;
    move-result-object v2
    invoke-virtual {v2}, Ljava/io/InputStream;->read()I
    invoke-virtual {v1}, Ljava/net/Socket;->getOutputStream()Ljava/io/OutputStream;
    move-result-object v2
    const/16 p0, 65
    invoke-virtual {v2,p0}, Ljava/io/OutputStream;->write(I)V
    invoke-virtual {v1}, Ljava/net/Socket;->close()V
    goto :start
  :end
    .catch Ljava/io/InterruptedIOException; { :start .. :end } :cancelled
    return-void
  :cancelled
    move-exception v1
    invoke-virtual {v0}, Ljava/net/ServerSocket;->close()V
    return-void
.end method
