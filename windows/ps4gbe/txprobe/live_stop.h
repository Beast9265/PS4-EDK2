/* SPDX-License-Identifier: GPL-2.0-only
 * M9: terminal, manually requested, measured stop. Never release or
 * restore the DMA allocation, even if the observed stop is clean.
 * The remove lock is held by LiveRequest's caller. Every MMIO access
 * is under LiveLock, and no pointer into Live survives an unlocked wait.
 */
static NTSTATUS LiveMeasureStop(PDEVICE_OBJECT fdo)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    KIRQL irql;
    MTS_LIVE_OWNER *l;
    ULONG result=1, before=~0U, after=~0U, pending=0, stable=0;
    ULONG obs[7]={~0U,~0U,~0U,~0U,~0U,~0U,~0U};
    ULONG guard[7]={~0U,0,0,0,0,0,~0U};
    ULONG totals[7]={~0U,~0U,~0U,~0U,~0U,~0U,~0U};
    ULONG cfg[0x90/4];
    BOOLEAN claimed=FALSE, issued=FALSE;
    ULONGLONG deadline;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    KeAcquireSpinLock(&e->LiveLock,&irql);
    l=e->Live;
    if(!l||!l->Active||l->Fault||!l->Published||e->StopInProgress) {
        KeReleaseSpinLock(&e->LiveLock,irql);
        goto report;
    }
    e->StopInProgress=TRUE; e->StopInterrupted=FALSE; claimed=TRUE;
    l->Active=0; l->Link=0;
    before=l->Ring.TxCount;
    guard[5]=LiveHeld.Raw&&LiveHeld.Adapter&&LiveHeld.PdoReference;
    KeReleaseSpinLock(&e->LiveLock,irql);

    /* No more publications or RX recycling. Drain the already-published
     * TX prefix, without kicking or touching a timed-out descriptor. */
    result=2;
    deadline=KeQueryInterruptTime()+10000000ULL;
    for(;;) {
        KeAcquireSpinLock(&e->LiveLock,&irql);
        l=e->Live;
        if(!l||e->StopInterrupted||!LiveLayout(l->Mapped,&l->Ring)) {
            result=3; KeReleaseSpinLock(&e->LiveLock,irql); break;
        }
        int n=0;
        for(ULONG j=0;j<MTS_NET_TX_LIMIT;++j) {
            n=LiveRetire(&l->Ring);
            if(n<=0) break;
        }
        after=l->Ring.TxCount;
        KeReleaseSpinLock(&e->LiveLock,irql);
        if(n<0) break;
        if(!after) { result=0; break; }
        if(KeQueryInterruptTime()>=deadline) break;
        TxWait1ms();
    }

    /* Stop even after a failed drain if the registers remain accessible.
     * Never rebase rings, reset hardware, clear BME, or free memory. */
    KeAcquireSpinLock(&e->LiveLock,&irql);
    l=e->Live;
    if(l&&!e->StopInterrupted) {
        if(l->Mapped&&TxRead(l->Mapped,0x54)==TX_MASK&&
           TxRead(l->Mapped,0x34)!=~0U&&TxRead(l->Mapped,0x38)!=~0U) {
            LiveTrip(l,9,TRUE);
            issued=TRUE;
        } else { LiveTrip(l,12,FALSE); result=3; }
    } else result=3;
    KeReleaseSpinLock(&e->LiveLock,irql);
    if(!issued) goto finish;

    deadline=KeQueryInterruptTime()+10000000ULL;
    for(;;) {
        KeAcquireSpinLock(&e->LiveLock,&irql);
        l=e->Live;
        if(!l||e->StopInterrupted) {
            result=3; KeReleaseSpinLock(&e->LiveLock,irql); goto finish;
        }
        LiveStopSnapshot(l->Mapped,obs);
        BOOLEAN stopped=LiveStopValid(&l->Ring,obs);
        KeReleaseSpinLock(&e->LiveLock,irql);
        if(stopped) break;
        if(KeQueryInterruptTime()>=deadline) { result=4; goto finish; }
        TxWait1ms();
    }
    /* Eight independent samples of the stopped registers and PCIe
     * Transactions Pending. A clean observation is not a DMA fence. */
    for(ULONG j=0;j<8;++j) {
        ULONG sample[7];
        TxWait1ms();
        KeAcquireSpinLock(&e->LiveLock,&irql);
        l=e->Live;
        BOOLEAN valid=l&&!e->StopInterrupted;
        KeReleaseSpinLock(&e->LiveLock,irql);
        if(!valid) { result=3; goto finish; }
        NTSTATUS s=TxReadConfig(e,cfg,sizeof(cfg));
        if(!NT_SUCCESS(s)||cfg[0]!=TX_ID||(cfg[1]&6U)!=6U||
           (cfg[0x80/4]&0xffU)!=0x10U||cfg[0x88/4]==~0U) {
            pending=~0U; result=5; goto finish;
        }
        if(cfg[0x88/4]&0x00200000U) ++pending;
        KeAcquireSpinLock(&e->LiveLock,&irql);
        l=e->Live;
        if(!l||e->StopInterrupted) {
            result=3; KeReleaseSpinLock(&e->LiveLock,irql); goto finish;
        }
        LiveStopSnapshot(l->Mapped,sample);
        if(LiveStopValid(&l->Ring,sample)&&RtlCompareMemory(sample,obs,sizeof(obs))==sizeof(obs))
            ++stable;
        KeReleaseSpinLock(&e->LiveLock,irql);
    }
    if(pending) { result=5; goto finish; }
    if(stable!=8) { result=6; goto finish; }

    KeAcquireSpinLock(&e->LiveLock,&irql);
    l=e->Live;
    if(!l||e->StopInterrupted) result=3;
    else {
        ULONG sample[7];
        LiveStopSnapshot(l->Mapped,sample);
        if(!LiveStopValid(&l->Ring,sample)||RtlCompareMemory(sample,obs,sizeof(obs))!=sizeof(obs))
            result=6;
        else {
            KeMemoryBarrier();
            LiveStopGuards(&l->Ring,LiveHeld.Raw,guard);
            guard[6]=sample[6];
            if(guard[0]&&!result) result=7;
        }
    }
    KeReleaseSpinLock(&e->LiveLock,irql);
finish:
    KeAcquireSpinLock(&e->LiveLock,&irql);
    l=e->Live;
    if(e->StopInterrupted||!l) result=3;
    if(l) {
        after=l->Ring.TxCount;
        totals[1]=obs[2]; totals[2]=obs[3];
        totals[3]=obs[4]; totals[4]=obs[5];
        totals[5]=l->Ring.Submitted; totals[6]=l->Ring.Completed;
        if(result) l->Fault=12;
        LiveReport(fdo,l,46);
    }
    if(claimed) e->StopInProgress=FALSE;
    KeReleaseSpinLock(&e->LiveLock,irql);
report:
    totals[0]=result;
    ULONG v[7]={result,before,after,obs[0],obs[1],pending,stable};
    NTSTATUS status=result?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS;
    TxLog(fdo,50,status,v,7);
    TxLog(fdo,51,status,guard,7);
    TxLog(fdo,52,status,totals,7);
    return status;
}
