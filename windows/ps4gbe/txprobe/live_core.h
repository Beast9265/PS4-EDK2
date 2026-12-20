/* SPDX-License-Identifier: GPL-2.0-only
 * Combined, polled DMA datapath, using the independently proven M5/M6
 * ownership and descriptor flags. All calls serialized by the hardware
 * owner's spin lock. No OS DMA buffers are exposed to NDIS. */
typedef struct {
    RX_LAYOUT Tx, Rx;
    ULONG TxSlot, RxSlot, TxLength;
    ULONG Submitted, Completed, RxGood, RxDropped;
    ULONGLONG TxStarted;
} LIVE_RING;

static ULONG LiveNext(ULONG slot) { return (slot+1U)%TX_SLOTS; }
static int LiveFrameValid(const UCHAR *p, ULONG n)
{
    return n>=14 && n<=1514 &&
        !(p[12]==0x81 && p[13]==0) && !(p[12]==0x88 && p[13]==0xa8);
}
static void LivePrepare(LIVE_RING *l)
{
    RtlZeroMemory((PVOID)l->Tx.Ring,TX_RING_BYTES);
    RtlZeroMemory(l->Tx.Pool,RX_POOL_BYTES);
    for (ULONG i=0;i<TX_SLOTS;++i) {
        l->Tx.Ring[i].Word[0]=TX_COWN|(i==TX_SLOTS-1U?TX_EOR:0);
        l->Tx.Ring[i].Word[2]=TX_SENTINEL;
    }
    RxPrepare(&l->Rx);
}
static int LiveLayout(PUCHAR m,const LIVE_RING *l)
{
    ULONG tx=TxRead(m,0x3c), rx=TxRead(m,0x40);
    return TxRead(m,0x54)==TX_MASK && TxRead(m,0x44)==l->Tx.RingBus &&
        TxRead(m,0x48)==l->Rx.RingBus && tx>=l->Tx.RingBus &&
        tx-l->Tx.RingBus<TX_SLOTS*16U && !(tx&15U) &&
        rx>=l->Rx.RingBus && rx-l->Rx.RingBus<TX_SLOTS*16U && !(rx&15U) &&
        !(TxRead(m,0x34)&~8U) && !(TxRead(m,0x38)&~8U);
}
/* Returns 0 idle/in flight, 1 completed, -1 corrupt. Timeout checked by caller. */
static int LiveRetire(LIVE_RING *l)
{
    if (!l->TxLength) return 0;
    ULONG i=l->TxSlot;
    volatile TX_DESC *d=&l->Tx.Ring[i];
    ULONG w=d->Word[0], eor=i==TX_SLOTS-1U?TX_EOR:0;
    if (!(w&TX_COWN)) return 0;
    KeMemoryBarrier();
    if (d->Word[1]!=l->Tx.PoolBus+i*RX_BUFFER_BYTES ||
        (w&0x7ffU)!=l->TxLength || (w&TX_EOR)!=eor) return -1;
    if (d->Word[2]>=TX_SENTINEL) return 0;
    d->Word[1]=d->Word[3]=0;
    d->Word[2]=TX_SENTINEL;
    d->Word[0]=TX_COWN|eor;
    l->TxLength=0;
    l->TxSlot=LiveNext(i);
    ++l->Completed;
    return 1;
}
static int LiveSubmit(LIVE_RING *l,const UCHAR *frame,ULONG n,ULONGLONG now)
{
    if (l->TxLength) return 0;
    if (!LiveFrameValid(frame,n)) return -2;
    ULONG i=l->TxSlot,eor=i==TX_SLOTS-1U?TX_EOR:0;
    volatile TX_DESC *d=&l->Tx.Ring[i];
    if (d->Word[0]!=(TX_COWN|eor)||d->Word[1]||
        d->Word[2]!=TX_SENTINEL||d->Word[3]) return -1;
    ULONG bytes=n<60U?60U:n;
    UCHAR *p=l->Tx.Pool+i*RX_BUFFER_BYTES;
    RtlCopyMemory(p,frame,n);
    if(bytes>n) RtlZeroMemory(p+n,bytes-n);
    d->Word[1]=l->Tx.PoolBus+i*RX_BUFFER_BYTES;
    d->Word[2]=d->Word[3]=0;
    d->Word[0]=TX_COWN|eor|0x30000000U|bytes;
    l->TxLength=bytes;
    l->TxStarted=now;
    ++l->Submitted;
    KeMemoryBarrier();
    d->Word[0]=eor|0x30000000U|bytes;
    KeMemoryBarrier();
    return 1;
}
/* 0 empty, 1 packet, 2 dropped + recycled, -1 corrupt (no recycle). */
static int LiveReceive(LIVE_RING *l,UCHAR *copy,ULONG *length)
{
    ULONG i=l->RxSlot,eor=i==TX_SLOTS-1U?TX_EOR:0;
    volatile TX_DESC *d=&l->Rx.Ring[i];
    ULONG w=d->Word[0], n=w&0x7ffU, expected=l->Rx.PoolBus+i*RX_BUFFER_BYTES;
    *length=0;
    if (!(w&TX_COWN)) return 0;
    KeMemoryBarrier();
    if (d->Word[1]!=expected || (w&TX_EOR)!=eor) return -1;
    const UCHAR *p=l->Rx.Pool+i*RX_BUFFER_BYTES;
    int result=2;
    if ((w&0x30000000U)==0x30000000U && !(w&RX_BAD_FLAGS) && LiveFrameValid(p,n)) {
        RtlCopyMemory(copy,p,n);
        *length=n;
        ++l->RxGood;
        result=1;
    } else ++l->RxDropped;
    d->Word[0]=TX_COWN|RX_BUFFER_BYTES|eor;
    d->Word[1]=expected;
    KeMemoryBarrier();
    d->Word[0]=RX_BUFFER_BYTES|eor;
    KeMemoryBarrier();
    l->RxSlot=LiveNext(i);
    return result;
}
