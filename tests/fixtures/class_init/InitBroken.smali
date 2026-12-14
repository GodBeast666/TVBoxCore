.class public LInitBroken;
.super Ljava/lang/Object;
.field public static value:I

.method static constructor <clinit>()V
    .registers 1
    const/16 v0, 42
    sput v0, LInitBroken;->value:I
    # Recursive calls are allowed but must not enter the fast method cache.
    invoke-static {}, LInitBroken;->read()I
    move-result v0
    sput v0, LInitProbe;->observed:I
    const/4 v0, 0
    invoke-virtual {v0}, Ljava/lang/Object;->hashCode()I
    return-void
.end method

.method public static read()I
    .registers 1
    sget v0, LInitBroken;->value:I
    return v0
.end method
