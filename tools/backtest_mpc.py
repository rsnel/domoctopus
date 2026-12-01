# backtest_mpc.py - an hourly replanning battery planner (dynamic programming
# over the day-ahead prices, a forecast of the net load) on the history
#
#   STROOM_DIR=stroom_report_... python3 backtest_mpc.py 2026|2027 4|6 yesterday|perfect margin
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
# GPL v3 or later, as domoctopus.
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from backtest_sim import *
import time
LEV=121
Eg=np.linspace(0,EMAX,LEV)

def plan(net, buy, sell, modes, E, term_price):
    """DP over the horizon, the mode for the first quarter (and the next 3)"""
    T=len(net)
    V=-Eg*term_price
    pol=np.zeros((T,LEV),dtype=int)
    for t in range(T-1,-1,-1):
        cs=[]
        for m in modes:
            E2,g=step(Eg,m,net[t]); E2=np.clip(E2,0,EMAX)
            cs.append(cost(g,buy[t],sell[t])+np.interp(E2,Eg,V))
        cs=np.array(cs); pol[t]=cs.argmin(0); V=cs.min(0)
    return pol

def known_until(ts):
    """day-ahead: after 13:00 local the prices of tomorrow are known"""
    d=pd.Timestamp(ts,unit='s',tz='UTC').tz_convert('Europe/Amsterdam')
    end=(d.normalize()+pd.Timedelta(days=2 if d.hour>=13 else 1))
    return int(end.timestamp())

def run(g, regime, modes, forecast, margin=0.0):
    net=(g.house_kwh-g.solar_kwh).to_numpy(); buy=g.buy.to_numpy(); ts=g.t.to_numpy()
    sell=g.sell.to_numpy() if regime=='2026' else buy-TAX
    # forecast of the net load: same quarter yesterday (or the truth)
    if forecast=='perfect': fc=net
    else: fc=np.concatenate([net[:96], net[:-96]])
    E=EMAX/2; tot=0.0; t=0
    while t<len(net):
        end=np.searchsorted(ts, known_until(ts[t]))
        h=slice(t,end)
        # energy at the end of what is known is worth the lowest price of it, less the losses
        tp=np.median(buy[h])*ETA
        # the margin: charging must beat discharging by margin (a cost per kWh moved)
        bb=buy[h]+margin/2; ss=sell[h]-margin/2
        pol=plan(fc[h], bb, ss, modes, E, tp)
        for k in range(min(4,end-t)):      # an hour, then plan again
            i=int(round(np.interp(E,Eg,np.arange(LEV))))
            m=modes[pol[k][i]]
            E1=E
            E,gq=step(E,m,net[t]); E=min(max(E,0),EMAX)
            out[0]+=max(0.0,(E1-E-LOSS))*ETA
            tot+=float(cost(gq,buy[t],sell[t])); t+=1
    pend=buy.mean()*ETA
    return tot-(E-EMAX/2)*pend, float(cost(net,buy,sell).sum())

out=[0.0]
segs=segments(q, 1758751200, 1796083200)
regime, modes, fc, margin = sys.argv[1], (MODES6 if sys.argv[2]=='6' else MODES4), sys.argv[3], float(sys.argv[4])
t0=time.time(); tot=nb=0.0; n=0
for g in segs:
    a,b=run(g,regime,modes,fc,margin); tot+=a; nb+=b; n+=len(g)
months=n/96/30.44
print("prices %s, %s modes, margin %.2f: saved %.1f EUR/month, %.0f kWh AC out/month = %.1f full cycles/month" % (regime, sys.argv[2], margin, (nb-tot)/months, out[0]/months, out[0]/months/(EMAX*ETA)))
