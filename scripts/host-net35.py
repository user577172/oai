#!/usr/bin/env python3
"""35: local UE ping via the modem, GTP-U transit via UPF. No namespaces or wrappers."""
import fcntl, ipaddress as ip, json, os, re, signal, subprocess, sys
from pathlib import Path
os.environ['PATH']='/usr/sbin:/usr/bin:/sbin:/bin'
os.umask(0o077)
state=Path('/run/oai-ue35.json')
name='oai_ue35'
lab=ip.ip_network('12.1.1.0/24')

def call(args,optional=False,text=None):
    p=subprocess.run(args.split(),input=text,text=True,capture_output=True,timeout=12)
    if p.returncode and not optional:
        raise RuntimeError(args+' : '+p.stderr.strip())
    return p.stdout.strip()

def check(ok,msg):
    if not ok: raise RuntimeError(msg)

def val(key):
    return call('sysctl -n net.ipv4.conf.'+key)

def setval(key,v):
    call('sysctl -q -w net.ipv4.conf.'+key+'='+str(v))

def link():
    links = json.loads(call('ip -j link show dev wwan0'))
    check(len(links) == 1, '找不到唯一的 wwan0 接口')
    return links[0]

def addr():
    # ip -4 -j can return [] for an existing device with only link-local IPv6.
    devices = json.loads(call('ip -4 -j addr show dev wwan0'))
    return [f"{a['local']}/{a['prefixlen']}"
            for dev in devices for a in dev.get('addr_info', [])
            if a.get('scope') == 'global']

def tables():
    return call('nft list tables').splitlines()

def nft(ue,targets,uid):
    # nft 1.0.2 cannot concatenate ipv4_addr and the integer type of icmp id.
    # Record only native, locally generated probes. The UPF copy needs its own conntrack zone.
    return '''table ip oai_ue35 {
 set baidu { type ipv4_addr; elements = { TARGETS } }
 set probes { typeof icmp id; flags dynamic,timeout; timeout 45s; size 128; }
 chain sent {
  type filter hook output priority raw; policy accept;
  oifname "wwan0" meta skuid UID ip saddr UEIP ip daddr @baidu icmp type echo-request update @probes { icmp id timeout 45s } counter
 }
 chain tagged {
  type filter hook prerouting priority raw; policy accept;
  iifname "tun0" ip saddr UEIP icmp type echo-request ip daddr @baidu icmp id @probes counter ct zone set 45235
  iifname "eno1" ip daddr 10.19.114.35 icmp type echo-reply ip saddr @baidu icmp id @probes counter ct zone set 45235
 }
 chain transit {
  type filter hook forward priority filter; policy accept;
  iifname "tun0" oifname "eno1" ip saddr UEIP ct zone 45235 icmp type echo-request ip daddr @baidu icmp id @probes counter accept
  iifname "eno1" oifname "tun0" ip daddr UEIP ct zone 45235 ct state established \
    icmp type echo-reply ip saddr @baidu icmp id @probes counter accept
  iifname { "tun0", "eno1" } counter drop
 }
 chain post {
  type nat hook postrouting priority srcnat; policy accept;
  iifname "tun0" oifname "eno1" ip saddr UEIP ct zone 45235 ip daddr @baidu icmp type echo-request counter snat to 10.19.114.35
 }
}
'''.replace('UEIP',ue).replace('TARGETS',', '.join(targets)).replace('UID',str(uid))

def persist(s):
    tmp=state.with_suffix('.new')
    tmp.write_text(json.dumps(s)); tmp.replace(state)

def rules(ue):
    return [f'pref 980 iif lo from {ue}/32 lookup 5235', f'pref 981 iif eno1 to {ue}/32 lookup 5235']


def rollback(s):
    u=s['ip']
    # Disable forwarding before the default-deny lab firewall is removed.
    for key,old in s['saved'].items():
        iface=key.split('.')[0]
        if call('ip link show dev '+iface,True) and val(key) != old:
            setval(key,old)
    if 'table ip '+name in tables():
        call('nft delete table ip '+name)
    for r in rules(u):
        call('ip -4 rule del '+r,True)
    for dst,dev in [('default','wwan0'),(u+'/32','tun0')]:
        call('ip -4 route del table 5235 '+dst+' dev '+dev,True)
    policy=call('ip -4 rule')
    if not re.search(r'^0:\s+from all lookup local$',policy,re.M):
        call('ip -4 rule add pref 0 lookup local')
    call('ip -4 rule del pref 1001 lookup local',True)
    if call('ip link show dev wwan0',True) and link()['ifindex']==s['index']:
        if s['cidr'] in addr():
            call('ip -4 addr del '+s['cidr']+' dev wwan0')
        check(s['cidr'] not in addr(),'wwan0 仍有实验地址')
        if not s['was_up'] and not addr() and not link().get('master'):
            call('ip link set wwan0 down')
    check(not re.search(r'^(980|981):|lookup 5235\b',call('ip -4 rule'),re.M),'实验策略未清除')
    check(not call('ip -4 route show table 5235',True),'实验路由未清除')
    state.unlink(missing_ok=True)

def verify(u,dst):
    checks=[
        (dst+' from '+u,'dev wwan0'),
        (dst+' from '+u+' iif tun0','dev eno1'),
        (u+' from '+dst+' iif eno1','dev tun0'),
        (u+' from '+dst+' iif wwan0','local '+u),
        (dst,'dev eno1')
    ]
    for query,want in checks:
        out=call('ip -4 route get '+query)
        check(want in out,'选路检查失败: '+out)

def preflight(targets):
    uid=int(os.environ['SUDO_UID'])
    check(uid>0, '使用普通用户执行 UE 脚本')
    check(targets and all(ip.IPv4Address(d).is_global for d in targets),'百度 IPv4 解析结果无效')
    check('inet 10.19.114.35/' in call('ip -4 addr show dev eno1'),'35 主机 eno1 地址不符')
    check('inet 12.1.1.1/24' in call('ip -4 addr show dev tun0'),'UPF tun0 未就绪')
    check(all('dev eno1' in call('ip -4 route get '+d) for d in targets),'主机默认出口已变化')
    card=link()
    check(not card.get('master') and 'POINTOPOINT' in card['flags'] and card.get('link_type')=='none',
          'wwan0 并非独立的 raw-IP 接口')
    if not state.exists():
        check(not addr(),'wwan0 已有其他 IPv4，未覆盖')
        check(val('all.forwarding')==val('tun0.forwarding')==val('eno1.forwarding')=='0',
              '发现已有转发配置，未覆盖')
        check('table ip '+name not in tables(),'同名 nft 表已存在')
        policy=call('ip -4 rule')
        check(re.search(r'^0:\s+from all lookup local$',policy,re.M),'不支持当前 local 策略')
        check(not re.search(r'^(980|981|1001):|lookup 5235\b',policy,re.M) and
              not call('ip -4 route show table 5235',True),'实验策略或路由表 5235 已占用')
        call('nft --check -f -',text=nft('12.1.1.2',targets,uid))
    return uid,card


def apply(cidr,targets):
    a=ip.IPv4Interface(cidr)
    check(a.network.subnet_of(lab) and a.ip not in (lab[0],lab[1],lab[-1]),'无效实验 IPv4')
    u=str(a.ip)
    uid,card=preflight(targets)
    if state.exists():
        old=json.loads(state.read_text())
        if (old['uid']==uid and old['cidr']==cidr and old['index']==card['ifindex'] and
                addr()==[cidr] and 'table ip '+name in tables()):
            try:
                verify(u,targets[0])
                call('nft -f -',text='flush set ip '+name+' baidu\nadd element ip '+name+' baidu { '+', '.join(targets)+' }\n')
                return
            except RuntimeError:
                pass
        rollback(old)
        uid,card=preflight(targets)
    defaults=call('ip -4 route show default')
    changes={'tun0.forwarding':'1','eno1.forwarding':'1','tun0.accept_local':'1'}
    for iface in ('wwan0','tun0'):
        k=iface+'.rp_filter'
        if max(int(val('all.rp_filter')),int(val(k)))==1:
            changes[k]='2'
    s=dict(ip=u,cidr=cidr,index=card['ifindex'],was_up='UP' in card['flags'],uid=uid,saved={k:val(k) for k in changes})
    persist(s)
    try:
        call('ip link set wwan0 up')
        call('ip -4 addr add '+cidr+' dev wwan0 noprefixroute')
        check(addr()==[cidr],'wwan0 地址已被其他管理器改变')
        call(f'ip -4 route add table 5235 {u}/32 dev tun0')
        # Raw-IP has no ARP peer. The gateway reported by QMI may be local on tun0.
        call(f'ip -4 route add table 5235 default dev wwan0 scope link src {u}')
        call('ip -4 rule add pref 1001 lookup local')
        call('ip -4 rule del pref 0 lookup local')
        for r in rules(u):
            call('ip -4 rule add '+r)
        call('nft -f -',text=nft(u,targets,uid))
        for k,v in changes.items():
            setval(k,v)
        verify(u,targets[0])
        check(call('ip -4 route show default')==defaults,'主机默认路由已变化')
    except BaseException:
        rollback(s)
        raise


def interrupted(signum,frame):
    raise RuntimeError(f'收到终止信号 {signum}')


if __name__=='__main__':
    signal.signal(signal.SIGTERM,interrupted)
    signal.signal(signal.SIGHUP,interrupted)
    try:
        with open('/run/lock/oai-ue35.lock','a') as lock:
            fcntl.flock(lock,fcntl.LOCK_EX)
            if sys.argv[1]=='down':
                if state.exists():
                    rollback(json.loads(state.read_text()))
            elif sys.argv[1]=='check':
                preflight(sys.argv[2:])
            elif sys.argv[1]=='up':
                apply(sys.argv[2],sys.argv[3:])
            else:
                sys.exit('用法：通过 ue35.sh 管理实验网络')
    except (OSError,RuntimeError,subprocess.TimeoutExpired,ValueError) as e:
        sys.exit(str(e))
