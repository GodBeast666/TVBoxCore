.class public LInitProbe;
.super Ljava/lang/Object;
.field public static observed:I

.method public static localeConstants()I
    .registers 4
    sget-object v0, Ljava/util/Locale;->ROOT:Ljava/util/Locale;
    if-eqz v0, :bad
    sget-object v1, Ljava/util/Locale;->ROOT:Ljava/util/Locale;
    if-ne v0, v1, :bad
    invoke-virtual {v0}, Ljava/util/Locale;->toLanguageTag()Ljava/lang/String;
    move-result-object v1
    const-string v2, "und"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :bad
    const-string v2, ""
    invoke-virtual {v0}, Ljava/util/Locale;->toString()Ljava/lang/String;
    move-result-object v1
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :bad
    sget-object v0, Ljava/util/Locale;->CHINA:Ljava/util/Locale;
    if-eqz v0, :bad
    sget-object v1, Ljava/util/Locale;->SIMPLIFIED_CHINESE:Ljava/util/Locale;
    if-ne v0, v1, :bad
    invoke-virtual {v0}, Ljava/util/Locale;->getVariant()Ljava/lang/String;
    move-result-object v1
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :bad
    invoke-virtual {v0}, Ljava/util/Locale;->getLanguage()Ljava/lang/String;
    move-result-object v1
    const-string v2, "zh"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :bad
    invoke-virtual {v0}, Ljava/util/Locale;->getCountry()Ljava/lang/String;
    move-result-object v1
    const-string v2, "CN"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v3
    if-eqz v3, :bad
    const/16 v0, 42
    return v0
  :bad
    const/4 v0, 0
    return v0
.end method

.method public static guestAbi()I
    .registers 5
    sget-object v0, Landroid/os/Build;->SUPPORTED_ABIS:[Ljava/lang/String;
    if-eqz v0, :bad
    array-length v1, v0
    const/4 v2, 2
    if-ne v1, v2, :bad
    sget-object v1, Landroid/os/Build;->SUPPORTED_64_BIT_ABIS:[Ljava/lang/String;
    sget-object v2, Landroid/os/Build;->SUPPORTED_32_BIT_ABIS:[Ljava/lang/String;
    const/4 v3, 0
    aget-object v1, v1, v3
    aget-object v2, v2, v3
    sget-object v4, Landroid/os/Build;->CPU_ABI:Ljava/lang/String;
    invoke-virtual {v4, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v4
    if-eqz v4, :bad
    sget-object v4, Landroid/os/Build;->CPU_ABI2:Ljava/lang/String;
    invoke-virtual {v4, v2}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v4
    if-eqz v4, :bad
    invoke-static {v0}, Ljava/util/Arrays;->toString([Ljava/lang/Object;)Ljava/lang/String;
    move-result-object v1
    const-string v2, "[arm64-v8a, armeabi-v7a]"
    invoke-virtual {v2, v1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v1
    if-eqz v1, :bad
    const-class v1, Landroid/os/Build;
    const-string v2, "SUPPORTED_ABIS"
    invoke-virtual {v1, v2}, Ljava/lang/Class;->getField(Ljava/lang/String;)Ljava/lang/reflect/Field;
    move-result-object v1
    invoke-virtual {v1, v3}, Ljava/lang/reflect/Field;->get(Ljava/lang/Object;)Ljava/lang/Object;
    move-result-object v1
    if-ne v0, v1, :bad
    const/16 v0, 42
    return v0
    :bad
    const/4 v0, -1
    return v0
.end method

.method public static bootstrap()I
    .registers 1
    :start
    invoke-static {}, LInitBroken;->read()I
    :end
    .catch Ljava/lang/NullPointerException; {:start .. :end} :caught
    const/4 v0, -1
    return v0
    :caught
    move-exception v0
    sget v0, LInitProbe;->observed:I
    return v0
.end method

.method public static first()I
    .registers 2
    :start
    sget v0, LInitChild;->value:I
    :end
    .catch Ljava/lang/Exception; {:start .. :end} :wrong
    .catch Ljava/lang/LinkageError; {:start .. :end} :caught
    :wrong
    const/4 v0, -1
    return v0
    :caught
    move-exception v0
    check-cast v0, Ljava/lang/ExceptionInInitializerError;
    invoke-virtual {v0}, Ljava/lang/ExceptionInInitializerError;->getException()Ljava/lang/Throwable;
    move-result-object v1
    invoke-virtual {v0}, Ljava/lang/ExceptionInInitializerError;->getCause()Ljava/lang/Throwable;
    move-result-object v0
    if-ne v0, v1, :wrong
    instance-of v0, v1, Ljava/lang/NullPointerException;
    if-eqz v0, :wrong
    sget v0, LInitProbe;->observed:I
    return v0
.end method

.method public static repeat()I
    .registers 1
    :start
    invoke-static {}, LInitBroken;->read()I
    :end
    .catch Ljava/lang/NoClassDefFoundError; {:start .. :end} :caught
    const/4 v0, -1
    return v0
    :caught
    move-exception v0
    invoke-virtual {v0}, Ljava/lang/Throwable;->getCause()Ljava/lang/Throwable;
    move-result-object v0
    instance-of v0, v0, Ljava/lang/ExceptionInInitializerError;
    if-eqz v0, :wrong
    const/4 v0, 1
    return v0
    :wrong
    const/4 v0, -1
    return v0
.end method

.method public static child()I
    .registers 1
    :start
    sget v0, LInitChild;->value:I
    :end
    .catch Ljava/lang/NoClassDefFoundError; {:start .. :end} :caught
    const/4 v0, -1
    return v0
    :caught
    move-exception v0
    sget v0, LInitProbe;->observed:I
    return v0
.end method

.method public static scriptTimeout()I
    .registers 8
    invoke-static {}, Lorg/mozilla/javascript/Context;->enter()Lorg/mozilla/javascript/Context;
    move-result-object v0
    const/4 v1, -1
    invoke-virtual {v0, v1}, Lorg/mozilla/javascript/Context;->setOptimizationLevel(I)V
    invoke-virtual {v0}, Lorg/mozilla/javascript/Context;->initStandardObjects()Lorg/mozilla/javascript/ScriptableObject;
    move-result-object v1
    const-string v2, "while(true){}"
    const-string v3, "interruption"
    const/4 v4, 1
    const/4 v5, 0
    :begin
    invoke-virtual/range {v0 .. v5}, Lorg/mozilla/javascript/Context;->evaluateString(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/String;ILjava/lang/Object;)Ljava/lang/Object;
    :end
    .catch Ljava/lang/RuntimeException; {:begin .. :end} :timeout
    const/4 v6, -1
    return v6
    :timeout
    move-exception v6
    invoke-static {}, Lorg/mozilla/javascript/Context;->exit()V
    const/4 v6, 1
    return v6
.end method

.method public static scriptScope()I
    .registers 8
    invoke-static {}, Lorg/mozilla/javascript/Context;->enter()Lorg/mozilla/javascript/Context;
    move-result-object v0
    const/4 v1, -1
    invoke-virtual {v0, v1}, Lorg/mozilla/javascript/Context;->setOptimizationLevel(I)V
    invoke-virtual {v0}, Lorg/mozilla/javascript/Context;->initStandardObjects()Lorg/mozilla/javascript/ScriptableObject;
    move-result-object v1
    const-string v2, "identity"
    new-instance v3, LScriptCallback;
    invoke-direct {v3}, LScriptCallback;-><init>()V
    invoke-static {v1, v2, v3}, Lorg/mozilla/javascript/ScriptableObject;->putProperty(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/Object;)V
    const-string v2, "number"
    const-string v3, "40"
    invoke-static {v1, v2, v3}, Lorg/mozilla/javascript/ScriptableObject;->putProperty(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/Object;)V
    const-string v2, "function test(n){return Number(identity(n))+2;}"
    const-string v3, "fixture"
    const/4 v4, 1
    const/4 v5, 0
    invoke-virtual/range {v0 .. v5}, Lorg/mozilla/javascript/Context;->evaluateString(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/String;ILjava/lang/Object;)Ljava/lang/Object;
    invoke-static {}, Lorg/mozilla/javascript/Context;->enter()Lorg/mozilla/javascript/Context;
    move-result-object v6
    if-ne v0, v6, :bad
    move-object v7, v1
    invoke-virtual {v0}, Lorg/mozilla/javascript/Context;->initStandardObjects()Lorg/mozilla/javascript/ScriptableObject;
    move-result-object v1
    const-string v2, "if(typeof test !== 'undefined') throw Error('shared scope');"
    invoke-virtual/range {v0 .. v5}, Lorg/mozilla/javascript/Context;->evaluateString(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/String;ILjava/lang/Object;)Ljava/lang/Object;
    invoke-static {}, Lorg/mozilla/javascript/Context;->exit()V
    move-object v1, v7
    const-string v2, "test(number)"
    invoke-virtual/range {v0 .. v5}, Lorg/mozilla/javascript/Context;->evaluateString(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;Ljava/lang/String;ILjava/lang/Object;)Ljava/lang/Object;
    move-result-object v6
    invoke-static {v6}, Lorg/mozilla/javascript/Context;->toString(Ljava/lang/Object;)Ljava/lang/String;
    move-result-object v6
    invoke-static {}, Lorg/mozilla/javascript/Context;->exit()V
    invoke-static {v6}, Ljava/lang/Integer;->parseInt(Ljava/lang/String;)I
    move-result v7
    return v7
    :bad
    const/4 v7, -1
    return v7
.end method

.method public static gsonDefaults()I
    .registers 4
    new-instance v0, Lcom/google/gson/Gson;
    invoke-direct {v0}, Lcom/google/gson/Gson;-><init>()V
    const-string v1, "[{\"score\":7,\"optional\":null,\"keep\":null}]"
    const-class v2, [LGsonDefaults;
    invoke-virtual {v0, v1, v2}, Lcom/google/gson/Gson;->fromJson(Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/Object;
    move-result-object v0
    check-cast v0, [LGsonDefaults;
    const/4 v1, 0
    aget-object v0, v0, v1
    iget-object v2, v0, LGsonDefaults;->optional:Ljava/lang/String;
    if-nez v2, :wrong
    iget-object v2, v0, LGsonDefaults;->values:[I
    if-eqz v2, :wrong
    aget v2, v2, v1
    iget v3, v0, LGsonDefaults;->score:I
    add-int/2addr v2, v3
    iget v3, v0, LGsonDefaults;->keep:I
    add-int/2addr v2, v3
    return v2
    :wrong
    const/4 v0, -1
    return v0
.end method

.method public static error()I
    .registers 1
    :start
    sget v0, LInitError;->value:I
    :end
    .catch Ljava/lang/UnsatisfiedLinkError; {:start .. :end} :caught
    const/4 v0, -1
    return v0
    :caught
    move-exception v0
    const/4 v0, 1
    return v0
.end method
