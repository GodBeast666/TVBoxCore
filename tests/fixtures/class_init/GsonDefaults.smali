.class public LGsonDefaults;
.super Ljava/lang/Object;

.field public final values:[I
.field public score:I
.field public keep:I
.field public optional:Ljava/lang/String;

.method private constructor <init>()V
    .registers 3
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    const/4 v0, 1
    new-array v0, v0, [I
    fill-array-data v0, :data
    iput-object v0, p0, LGsonDefaults;->values:[I
    const/4 v1, 3
    iput v1, p0, LGsonDefaults;->keep:I
    iput v1, p0, LGsonDefaults;->score:I
    const-string v0, "initial"
    iput-object v0, p0, LGsonDefaults;->optional:Ljava/lang/String;
    return-void
    :data
    .array-data 4
        32t 0t 0t 0t
    .end array-data
.end method
