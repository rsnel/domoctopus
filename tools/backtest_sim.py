# backtest_sim.py - the battery and the bill per quarter, for backtests on the
# output of stroom_analyze.py (set STROOM_DIR to its directory)
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
# GPL v3 or later, as domoctopus.
import os, pandas as pd, numpy as np, sys
D=os.environ.get('STROOM_DIR', '.').rstrip('/') + '/'
q=pd.read_csv(D+'quarters.csv.gz')
q['dt']=pd.to_datetime(q.t,unit='s',utc=True).dt.tz_convert('Europe/Amsterdam')
TAX=0.09161*1.21          # energy tax incl. VAT 2026 (what sell loses in 2027)

# usable battery: 25 % .. 100 % of 3080 Ah at the OCV of the model, DC kWh
ocv=dict(pd.read_csv(D+'batsoc_tables.csv').query("table=='batconsts'").set_index('name').value)
pts=sorted((int(k[4:])/1000, v) for k,v in ocv.items() if k.startswith('ocv_'))
xs=np.array([p[0] for p in pts]); ys=np.array([p[1] for p in pts])
s=np.linspace(0.25,1,1000); EMAX=float(np.trapezoid(np.interp(s,xs,ys),s)*16*ocv['cap_ah']/1000)
ETA=0.926                 # AC<->DC, each way (measured)
PMAX=9.0/4                # kWh AC per quarter
LOSS=0.025                # kWh DC per quarter: standby and drain (100 W)

def segments(q, t0, t1):
    """contiguous stretches with house, solar and prices; gaps up to 2 h interpolated"""
    x=q[(q.t>=t0)&(q.t<t1)].copy()
    for c in ['house_kwh','solar_kwh','buy','sell']:
        x[c]=x[c].interpolate(limit=8, limit_area='inside')
    ok=x[['house_kwh','solar_kwh','buy']].notna().all(axis=1)
    seg=(ok!=ok.shift()).cumsum()
    return [g for _,g in x[ok].groupby(seg[ok]) if len(g)>96]

def cost(net, buy, sell):
    return np.where(net>0, net*buy, net*sell)

def step(E, mode, n):
    """one quarter: battery DC energy E, mode, the net load n (AC kWh, + need);
    returns new E and the grid (AC kWh, + import)"""
    dis_ok = mode in ('ZERO','NOCHRG')
    chg_ok = mode in ('ZERO','NODISC')
    if mode=='CHARGE':
        a = np.minimum(PMAX, (EMAX-E)/ETA)          # AC in
        return E+a*ETA-LOSS, n+a
    if mode=='DISCHARGE':
        a = np.minimum(PMAX, np.maximum(E,0)*ETA)
        return E-a/ETA-LOSS, n-a
    g=n.copy() if hasattr(n,'copy') else n
    if dis_ok:
        a=np.where(n>0, np.minimum(np.minimum(n,PMAX), np.maximum(E,0)*ETA), 0)
        E=E-a/ETA; g=g-a
    if chg_ok:
        a=np.where(n<0, np.minimum(np.minimum(-n,PMAX), np.maximum(EMAX-E,0)/ETA), 0)
        E=E+a*ETA; g=g+a
    return E-LOSS, g

MODES4=['ZERO','NODISC','NOCHRG','IDLE']
MODES6=MODES4+['CHARGE','DISCHARGE']

def dp(net, buy, sell, modes, E0, levels=241, terminal=None):
    """perfect foresight: the cheapest sequence of modes; E on a grid,
    interpolated value function"""
    Eg=np.linspace(0,EMAX,levels)
    V=np.zeros(levels) if terminal is None else terminal(Eg)
    T=len(net)
    for t in range(T-1,-1,-1):
        best=np.full(levels,np.inf)
        for m in modes:
            E2,g=step(Eg,m,net[t])
            E2=np.clip(E2,0,EMAX)
            c=cost(g,buy[t],sell[t])+np.interp(E2,Eg,V)
            best=np.minimum(best,c)
        V=best
    return float(np.interp(E0,Eg,V))

def simulate(net, buy, sell, policy, E0):
    E=E0; tot=0.0
    for t in range(len(net)):
        m=policy(t,E)
        E,g=step(E,m,net[t]); E=min(max(E,0),EMAX)
        tot+=float(cost(g,buy[t],sell[t]))
    return tot, E
