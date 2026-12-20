/* SPDX-License-Identifier: GPL-2.0-only
 * Combined, polled DMA datapath, using the independently proven M5/M6
 * ownership and descriptor flags. All calls serialized by the hardware
 * owner's spin lock. No OS DMA buffers are exposed to NDIS. */
typedef struct {
    RX_LAYOUT Tx, Rx;
    ULONG TxHead, TxTail, TxCount, RxSlot;
    ULONG TxLength[TX_SLOTS];
    ULONG Submitted, Completed, RxGood, RxDropped;
    ULONGLONG TxStarted[TX_SLOTS];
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
static int LiveLedgerValid(const LIVE_RING *l)
{
    return l->TxHead<TX_SLOTS && l->TxTail<TX_SLOTS &&
        l->TxCount<=MTS_NET_TX_LIMIT &&
        (l->Submitted-l->Completed)==l->TxCount &&
        ((l->TxTail+l->TxCount)%TX_SLOTS)==l->TxHead;
}
static int LiveRetire(LIVE_RING *l)
{
    if(!LiveLedgerValid(l)) return -1;
    if(!l->TxCount) return 0;
    ULONG i=l->TxTail;
    if(l->TxLength[i]<60U||l->TxLength[i]>1514U) return -1;
    volatile TX_DESC *d=&l->Tx.Ring[i];
    ULONG w=d->Word[0], eor=i==TX_SLOTS-1U?TX_EOR:0;
    if (!(w&TX_COWN)) return 0;
    KeMemoryBarrier();
    if (d->Word[1]!=l->Tx.PoolBus+i*RX_BUFFER_BYTES ||
        (w&0x7ffU)!=l->TxLength[i] || (w&TX_EOR)!=eor) return -1;
    if (d->Word[2]>=TX_SENTINEL) return 0;
    d->Word[1]=d->Word[3]=0;
    d->Word[2]=TX_SENTINEL;
    d->Word[0]=TX_COWN|eor;
    l->TxLength[i]=0;
    l->TxStarted[i]=0;
    l->TxTail=LiveNext(i);
    --l->TxCount;
    ++l->Completed;
    return 1;
}
static int LiveSubmit(LIVE_RING *l,const UCHAR *frame,ULONG n,ULONGLONG now)
{
    if(!LiveLedgerValid(l)) return -1;
    if(l->TxCount==MTS_NET_TX_LIMIT) return 0;
    if (!LiveFrameValid(frame,n)) return -2;
    ULONG i=l->TxHead,eor=i==TX_SLOTS-1U?TX_EOR:0;
    volatile TX_DESC *d=&l->Tx.Ring[i];
    if (l->TxLength[i]||d->Word[0]!=(TX_COWN|eor)||d->Word[1]||
        d->Word[2]!=TX_SENTINEL||d->Word[3]) return -1;
    ULONG bytes=n<60U?60U:n;
    UCHAR *p=l->Tx.Pool+i*RX_BUFFER_BYTES;
    RtlCopyMemory(p,frame,n);
    if(bytes>n) RtlZeroMemory(p+n,bytes-n);
    d->Word[1]=l->Tx.PoolBus+i*RX_BUFFER_BYTES;
    d->Word[2]=d->Word[3]=0;
    d->Word[0]=TX_COWN|eor|0x30000000U|bytes;
    l->TxLength[i]=bytes;
    l->TxStarted[i]=now;
    l->TxHead=LiveNext(i);
    ++l->TxCount;
    ++l->Submitted;
    KeMemoryBarrier();
    d->Word[0]=eor|0x30000000U|bytes;
    KeMemoryBarrier();
    return 1;
}
static int LiveTimedOut(const LIVE_RING *l,ULONGLONG now)
{
    return l->TxCount && now-l->TxStarted[l->TxTail]>10000000ULL;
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



/* Read-only stopped generation evidence, usable by the portable test. */
static void LiveStopSnapshot(PUCHAR m,ULONG *v)
{
    v[0]=TxRead(m,0x34); v[1]=TxRead(m,0x38);
    v[2]=TxRead(m,0x3c); v[3]=TxRead(m,0x40);
    v[4]=TxRead(m,0x44); v[5]=TxRead(m,0x48); v[6]=TxRead(m,0x54);
}
static int LiveStopValid(const LIVE_RING *l,const ULONG *v)
{
    return !v[0]&&!v[1]&&v[6]==TX_MASK&&v[4]==l->Tx.RingBus&&
        v[5]==l->Rx.RingBus&&v[2]>=v[4]&&v[2]-v[4]<TX_SLOTS*16U&&
        !(v[2]&15U)&&v[3]>=v[5]&&v[3]-v[5]<TX_SLOTS*16U&&!(v[3]&15U);
}
static int LiveRawGuard(const RX_LAYOUT *l, UCHAR *raw)
{
    /* Offsets are from the immutable, planned common-buffer layout. */
    if(!raw) return 0;
    ULONGLONG offset=(ULONGLONG)((UCHAR *)l->Ring-raw);
    if(offset>RX_RAW_BYTES-TX_RING_BYTES-RX_POOL_BYTES||
       l->Pool!=(UCHAR *)l->Ring+TX_RING_BYTES) return 0;
    for(ULONG j=0;j<(ULONG)offset;++j) if(raw[j]!=0xa5) return 0;
    for(ULONG j=(ULONG)offset+TX_RING_BYTES+RX_POOL_BYTES;j<RX_RAW_BYTES;++j)
        if(raw[j]!=0xa5) return 0;
    return 1;
}
static void LiveStopGuards(LIVE_RING *l,UCHAR *raw,ULONG *v)
{
    ULONG owned;
    v[1]=0;
    for(ULONG j=0;j<TX_SLOTS;++j) {
        volatile TX_DESC *d=&l->Tx.Ring[j];
        if(d->Word[0]==(TX_COWN|(j==TX_SLOTS-1U?TX_EOR:0))&&
           !d->Word[1]&&d->Word[2]==TX_SENTINEL&&!d->Word[3]&&
           !l->TxLength[j]&&!l->TxStarted[j]) ++v[1];
    }
    ULONG rx=RxCheckGuards(&l->Rx,&v[2],&v[3],&owned);
    for(ULONG j=TX_SLOTS*16U;j<TX_RING_BYTES;++j)
        if(((volatile UCHAR *)l->Tx.Ring)[j]) v[3]=0;
    v[4]=raw&&LiveRawGuard(&l->Tx,raw)&&LiveRawGuard(&l->Rx,raw+RX_RAW_BYTES);
    v[0]=!LiveLedgerValid(l)||l->TxCount||v[1]!=TX_SLOTS||rx||!v[3]||!v[4]||!v[5];
}
