.class public Lfixture/lookup/LookupBase;
.super Ljava/lang/Object;

.field protected protectedNumber:I
.field private privateNumber:I

.method public constructor <init>()V
    .registers 2
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    const/16 v0, 11
    iput v0, p0, Lfixture/lookup/LookupBase;->protectedNumber:I
    const/16 v0, 19
    iput v0, p0, Lfixture/lookup/LookupBase;->privateNumber:I
    return-void
.end method

.method private secret()I
    .registers 2
    const/4 v0, 5
    return v0
.end method

.method public explode()V
    .registers 2
    new-instance v0, Ljava/lang/IllegalStateException;
    invoke-direct {v0}, Ljava/lang/IllegalStateException;-><init>()V
    throw v0
.end method
