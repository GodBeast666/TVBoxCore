.class public Numeric
.super java/lang/Object
.method public static main([Ljava/lang/String;)V
  .limit locals 3
  .limit stack 3
  iconst_0
  istore 1
again:
  iload_1
  invokestatic java/lang/Character/getNumericValue(I)I
  istore 2
  iload_2
  iconst_m1
  if_icmpeq next
  getstatic java/lang/System/out Ljava/io/PrintStream;
  iload_1
  invokevirtual java/io/PrintStream/println(I)V
  getstatic java/lang/System/out Ljava/io/PrintStream;
  iload_2
  invokevirtual java/io/PrintStream/println(I)V
next:
  iinc 1 1
  iload_1
  ldc 1114112
  if_icmplt again
  return
.end method

