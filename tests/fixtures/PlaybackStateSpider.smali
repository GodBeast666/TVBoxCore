.class public final Lcom/github/catvod/spider/Cloud_quark;
.super Ljava/lang/Object;
.implements Landroid/content/DialogInterface$OnDismissListener;
.implements Landroid/content/DialogInterface$OnClickListener;

.field private dismissed:Z
.field private clicked:I

.field public static tF:Z
.field public static N:Ljava/lang/String; = "fixture-uninitialized"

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
    const/4 v0, 0x0
    invoke-static {v0}, Ljava/lang/Integer;->numberOfLeadingZeros(I)I
    move-result v0
    const/16 v1, 0x20
    if-ne v0, v1, :bad
    const/4 v0, -0x1
    invoke-static {v0}, Ljava/lang/Integer;->numberOfLeadingZeros(I)I
    move-result v0
    if-nez v0, :bad
    const/16 v0, 0x100
    invoke-static {v0}, Ljava/lang/Integer;->numberOfLeadingZeros(I)I
    move-result v0
    const/16 v1, 0x17
    if-ne v0, v1, :bad
    const-string v0, "{\"leadingZeros\":true}"
    return-object v0
    :bad
    const-string v0, "{\"leadingZeros\":false}"
    return-object v0
.end method

.method public playerContent(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;
    .registers 6
    const-string v0, "fixture-dialog-id"
    invoke-virtual {v0, p2}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :normal
    invoke-direct {p0}, Lcom/github/catvod/spider/Cloud_quark;->waitForChoice()Ljava/lang/String;
    move-result-object v0
    return-object v0
    :normal
    sget-boolean v0, Lcom/github/catvod/spider/Cloud_quark;->tF:Z
    if-nez v0, :clobbered
    sget-object v0, Lcom/github/catvod/spider/Cloud_quark;->N:Ljava/lang/String;
    const-string v1, "fixture-uninitialized"
    invoke-virtual {v1, v0}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :clobbered
    const-string v0, "{\"state\":\"preserved\"}"
    return-object v0
    :clobbered
    const-string v0, "{\"state\":\"clobbered\"}"
    return-object v0
.end method

.method private waitForChoice()Ljava/lang/String;
    .registers 6
    const/4 v0, 0x0
    iput-boolean v0, p0, Lcom/github/catvod/spider/Cloud_quark;->dismissed:Z
    const/4 v3, -0x1
    iput v3, p0, Lcom/github/catvod/spider/Cloud_quark;->clicked:I
    new-instance v1, Landroid/app/AlertDialog$Builder;
    invoke-direct {v1, v0}, Landroid/app/AlertDialog$Builder;-><init>(Landroid/content/Context;)V
    const-string v2, "First"
    const-string v4, "Second"
    filled-new-array {v2, v4}, [Ljava/lang/String;
    move-result-object v2
    invoke-virtual {v1, v2, v3, p0}, Landroid/app/AlertDialog$Builder;->setSingleChoiceItems([Ljava/lang/CharSequence;ILandroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;
    invoke-virtual {v1}, Landroid/app/AlertDialog$Builder;->create()Landroid/app/AlertDialog;
    move-result-object v1
    invoke-virtual {v1, p0}, Landroid/app/Dialog;->setOnDismissListener(Landroid/content/DialogInterface$OnDismissListener;)V
    invoke-virtual {v1}, Landroid/app/Dialog;->show()V
    iget-boolean v0, p0, Lcom/github/catvod/spider/Cloud_quark;->dismissed:Z
    if-nez v0, :dismissed
    iget v0, p0, Lcom/github/catvod/spider/Cloud_quark;->clicked:I
    const/4 v1, 0x1
    if-ne v0, v1, :wrong
    const-string v0, "{\"choice\":1,\"dismissed\":false}"
    return-object v0
    :wrong
    const-string v0, "{\"choice\":-1}"
    return-object v0
    :dismissed
    const-string v0, ""
    return-object v0
.end method

.method public onClick(Landroid/content/DialogInterface;I)V
    .registers 4
    iput p2, p0, Lcom/github/catvod/spider/Cloud_quark;->clicked:I
    invoke-direct {p0}, Lcom/github/catvod/spider/Cloud_quark;->showBitmap()V
    return-void
.end method

.method private showBitmap()V
    .registers 11
    const/4 v6, 0x2
    const/4 v7, 0x1
    sget-object v0, Landroid/graphics/Bitmap$Config;->ARGB_8888:Landroid/graphics/Bitmap$Config;
    invoke-static {v6, v7, v0}, Landroid/graphics/Bitmap;->createBitmap(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;
    move-result-object v0
    const/4 v2, 0x0
    const/high16 v8, -256
    const/4 v9, -0x1
    filled-new-array {v8, v9}, [I
    move-result-object v1
    const/4 v3, 0x2
    const/4 v4, 0x0
    const/4 v5, 0x0
    invoke-virtual/range {v0 .. v7}, Landroid/graphics/Bitmap;->setPixels([IIIIIII)V

    new-instance v1, Landroid/widget/ImageView;
    invoke-direct {v1, v2}, Landroid/widget/ImageView;-><init>(Landroid/content/Context;)V
    invoke-virtual {v1, v0}, Landroid/widget/ImageView;->setImageBitmap(Landroid/graphics/Bitmap;)V
    new-instance v3, Landroid/widget/FrameLayout;
    invoke-direct {v3, v2}, Landroid/widget/FrameLayout;-><init>(Landroid/content/Context;)V
    new-instance v4, Landroid/widget/FrameLayout$LayoutParams;
    invoke-direct {v4, v6, v7}, Landroid/widget/FrameLayout$LayoutParams;-><init>(II)V
    check-cast v3, Landroid/view/ViewGroup;
    check-cast v1, Landroid/view/View;
    check-cast v4, Landroid/view/ViewGroup$LayoutParams;
    invoke-virtual {v3, v1, v4}, Landroid/view/ViewGroup;->addView(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V
    new-instance v0, Landroid/app/AlertDialog$Builder;
    invoke-direct {v0, v2}, Landroid/app/AlertDialog$Builder;-><init>(Landroid/content/Context;)V
    invoke-virtual {v0, v3}, Landroid/app/AlertDialog$Builder;->setView(Landroid/view/View;)Landroid/app/AlertDialog$Builder;
    invoke-virtual {v0}, Landroid/app/AlertDialog$Builder;->show()Landroid/app/AlertDialog;
    return-void
.end method

.method public onDismiss(Landroid/content/DialogInterface;)V
    .registers 3
    const/4 v0, 0x1
    iput-boolean v0, p0, Lcom/github/catvod/spider/Cloud_quark;->dismissed:Z
    return-void
.end method
