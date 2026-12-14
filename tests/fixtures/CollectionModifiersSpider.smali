.class public Lcom/github/catvod/spider/CollectionModifiersSpider;
.super Ljava/lang/Object;

.method public constructor <init>()V
    .locals 0
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    return-void
.end method

.method public init(Landroid/content/Context;Ljava/lang/String;)V
    .locals 0
    return-void
.end method

.method public homeContent(Z)Ljava/lang/String;
    .locals 3
    const-class v0, Ljava/util/Map;
    invoke-virtual {v0}, Ljava/lang/Class;->getModifiers()I
    move-result v0
    const/16 v1, 0x601
    if-ne v0, v1, :fail
    invoke-static {v0}, Ljava/lang/reflect/Modifier;->isInterface(I)Z
    move-result v0
    if-eqz v0, :fail
    const-class v0, Ljava/util/AbstractMap;
    invoke-virtual {v0}, Ljava/lang/Class;->getModifiers()I
    move-result v0
    const/16 v1, 0x401
    if-ne v0, v1, :fail
    invoke-static {v0}, Ljava/lang/reflect/Modifier;->isInterface(I)Z
    move-result v0
    if-nez v0, :fail
    const-class v0, Ljava/util/HashMap;
    invoke-virtual {v0}, Ljava/lang/Class;->getModifiers()I
    move-result v0
    const/16 v1, 0x1
    if-ne v0, v1, :fail
    invoke-static {v0}, Ljava/lang/reflect/Modifier;->isInterface(I)Z
    move-result v0
    if-nez v0, :fail
    const-class v0, Ljava/lang/String;
    invoke-virtual {v0}, Ljava/lang/Class;->getModifiers()I
    move-result v1
    const/16 v2, 0x11
    if-ne v1, v2, :fail
    invoke-virtual {v0}, Ljava/lang/Class;->isAnonymousClass()Z
    move-result v1
    if-nez v1, :fail
    invoke-virtual {v0}, Ljava/lang/Class;->isLocalClass()Z
    move-result v1
    if-nez v1, :fail
    invoke-virtual {v0}, Ljava/lang/Class;->getDeclaringClass()Ljava/lang/Class;
    move-result-object v0
    if-eqz v0, :continue_ok
    goto :fail
    :continue_ok
    const-string v0, "{\"modifiers\":true}"
    return-object v0
    :fail
    const-string v0, "{\"modifiers\":false}"
    return-object v0
.end method
