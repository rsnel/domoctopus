#!/usr/bin/env python3
"""reference for test_dayplan: the planner of tools/backtest_mpc.py on
synthetic data; writes test_dayplan.ref (the data, the policy, value0)"""
import numpy as np, sys

EMAX, ETA, PMAX, LOSS, LEV = 123.8, 0.926, 13.8/4, 0.025, 121
Eg = np.linspace(0, EMAX, LEV)
MODES6 = ['ZERO', 'NODISC', 'NOCHRG', 'IDLE', 'CHARGE', 'DISCHARGE']
NUM = {'IDLE': 0, 'CHARGE': 1, 'DISCHARGE': 2, 'ZERO': 3, 'NODISC': 4, 'NOCHRG': 5}

def cost(net, buy, sell):
    return np.where(net > 0, net*buy, net*sell)

def step(E, mode, n):
    dis_ok = mode in ('ZERO', 'NOCHRG')
    chg_ok = mode in ('ZERO', 'NODISC')
    if mode == 'CHARGE':
        a = np.minimum(PMAX, (EMAX-E)/ETA)
        return E+a*ETA-LOSS, n+a
    if mode == 'DISCHARGE':
        a = np.minimum(PMAX, np.maximum(E, 0)*ETA)
        return E-a/ETA-LOSS, n-a
    g = n
    if dis_ok:
        a = np.where(n > 0, np.minimum(np.minimum(n, PMAX), np.maximum(E, 0)*ETA), 0)
        E = E-a/ETA; g = g-a
    if chg_ok:
        a = np.where(n < 0, np.minimum(np.minimum(-n, PMAX), np.maximum(EMAX-E, 0)/ETA), 0)
        E = E+a*ETA; g = g+a
    return E-LOSS, g

def plan(net, buy, sell, modes, term_price):
    T = len(net)
    V = -Eg*term_price
    pol = np.zeros((T, LEV), dtype=int)
    for t in range(T-1, -1, -1):
        cs = []
        for m in modes:
            E2, g = step(Eg, m, net[t]); E2 = np.clip(E2, 0, EMAX)
            cs.append(cost(g, buy[t], sell[t])+np.interp(E2, Eg, V))
        cs = np.array(cs); pol[t] = cs.argmin(0); V = cs.min(0)
    return pol, V[0]

rs = np.random.RandomState(20261201)
T = 192
h = np.arange(T)/4.0
buy = 0.25+0.10*np.sin((h-14)/24*2*np.pi)+0.03*rs.randn(T)
sell = buy-0.02*(np.arange(T) >= 96)
net = 0.3+0.4*rs.rand(T)-3.0*np.clip(np.sin((h % 24-6)/12*np.pi), 0, None)*(1+0.3*rs.randn(T))
margin = float(sys.argv[1]) if len(sys.argv) > 1 else 0.05
bb, ss = buy+margin/2, sell-margin/2
tp = np.median(buy)*ETA
pol, v0 = plan(net, bb, ss, MODES6, tp)
with open('test_dayplan.ref', 'w') as f:
    f.write("%d %d %.17g %.17g %.17g %.17g %.17g %.17g %.17g\n" % (T, LEV, EMAX, ETA, PMAX, LOSS, margin, tp, v0))
    for t in range(T):
        f.write("%.17g %.17g %.17g " % (net[t], buy[t], sell[t]))
        f.write("".join(str(NUM[MODES6[k]]) for k in pol[t]) + "\n")
