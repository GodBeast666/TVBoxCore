.class public Lcom/github/catvod/spider/BuildFieldProbe;
.super Ljava/lang/Object;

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
    .registers 8
    const/4 v0, 0
    const-string v1, "android.os.Build"
    invoke-static {v1}, Ljava/lang/Class;->forName(Ljava/lang/String;)Ljava/lang/Class;
    move-result-object v1
    const-string v2, "MANUFACTURER"
    invoke-virtual {v1,v2}, Ljava/lang/Class;->getField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v2
    invoke-virtual {v2,v0}, Ljava/lang/reflect/Field;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v3
    sget-object v4, Landroid/os/Build;->MANUFACTURER:Ljava/lang/String;
    invoke-virtual {v4,v3}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :failed
    const-string v2, "MODEL"
    invoke-virtual {v1,v2}, Ljava/lang/Class;->getDeclaredField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v2
    invoke-virtual {v2,v0}, Ljava/lang/reflect/Field;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v3
    sget-object v4, Landroid/os/Build;->MODEL:Ljava/lang/String;
    invoke-virtual {v4,v3}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :failed
    const-class v2, Landroid/os/Build$VERSION;
    const-string v3, "SDK_INT"
    invoke-virtual {v2,v3}, Ljava/lang/Class;->getField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v2
    invoke-virtual {v2,v0}, Ljava/lang/reflect/Field;->getInt(Ljava/lang/Object;)I
    move-result v2
    sget v4, Landroid/os/Build$VERSION;->SDK_INT:I
    if-ne v2,v4,:failed
  :try_lookup
    invoke-virtual {v1,v3}, Ljava/lang/Class;->getField(Ljava/lang/String;)Ljava/lang/reflect/Field;
  :end_lookup
    .catch Ljava/lang/NoSuchFieldException; { :try_lookup .. :end_lookup } :ok
  :failed
    const-string v0, "false"
    return-object v0
  :ok
    move-exception v2
    const-string v0, "true"
    return-object v0
.end method
