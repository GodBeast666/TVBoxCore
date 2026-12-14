.class public LNativeLinkageProbe;
.super Ljava/lang/Object;

.method public static native missing(JJ)I
.end method

.method public static specific()I
    .registers 4
    const-wide/16 v0, 0x0
    const-wide/16 v2, 0x0
    :try_start
    invoke-static {v0, v1, v2, v3}, LNativeLinkageProbe;->missing(JJ)I
    :try_end
    .catch Ljava/lang/UnsatisfiedLinkError; {:try_start .. :try_end} :caught
    const/4 v0, 0x0
    return v0
    :caught
    move-exception v0
    const/4 v0, 0x1
    return v0
.end method

.method public static inherited()I
    .registers 4
    const-wide/16 v0, 0x0
    const-wide/16 v2, 0x0
    :try_start
    invoke-static {v0, v1, v2, v3}, LNativeLinkageProbe;->missing(JJ)I
    :try_end
    .catch Ljava/lang/Exception; {:try_start .. :try_end} :wrong
    .catch Ljava/lang/LinkageError; {:try_start .. :try_end} :caught
    const/4 v0, 0x0
    return v0
    :wrong
    move-exception v0
    const/4 v0, 0x2
    return v0
    :caught
    move-exception v0
    const/4 v0, 0x1
    return v0
.end method

.method public static uncaught()I
    .registers 4
    const-wide/16 v0, 0x0
    const-wide/16 v2, 0x0
    :try_start
    invoke-static {v0, v1, v2, v3}, LNativeLinkageProbe;->missing(JJ)I
    :try_end
    .catch Ljava/lang/Exception; {:try_start .. :try_end} :wrong
    const/4 v0, 0x0
    return v0
    :wrong
    move-exception v0
    const/4 v0, 0x2
    return v0
.end method

.method public static main([Ljava/lang/String;)V
    .registers 3
    sget-object v0, Ljava/lang/System;->out:Ljava/io/PrintStream;
    invoke-static {}, LNativeLinkageProbe;->specific()I
    move-result v1
    invoke-virtual {v0, v1}, Ljava/io/PrintStream;->println(I)V
    invoke-static {}, LNativeLinkageProbe;->inherited()I
    move-result v1
    invoke-virtual {v0, v1}, Ljava/io/PrintStream;->println(I)V
    invoke-static {}, LNativeLinkageProbe;->uncaught()I
    move-result v1
    invoke-virtual {v0, v1}, Ljava/io/PrintStream;->println(I)V
    return-void
.end method
