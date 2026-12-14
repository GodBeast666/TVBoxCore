.class public LScriptCallback;
.super Lorg/mozilla/javascript/BaseFunction;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Lorg/mozilla/javascript/BaseFunction;-><init>()V
    return-void
.end method

.method public call(Lorg/mozilla/javascript/Context;Lorg/mozilla/javascript/Scriptable;Lorg/mozilla/javascript/Scriptable;[Ljava/lang/Object;)Ljava/lang/Object;
    .registers 6
    const/4 v0, 0
    aget-object v0, p4, v0
    return-object v0
.end method
