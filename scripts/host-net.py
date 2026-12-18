#!/usr/bin/env python3
"""241: local UE ping via the modem, GTP-U transit via UPF. No namespaces or wrappers."""
import fcntl, ipaddress as ip, json, os, pathlib, re, signal, subprocess, sys
from pathlib import Path
os.environ['PATH']='/usr/sbin:/usr/bin:/sbin:/bin'
os.umask(0o077)
state=Path('/run/oai-ue-native.json')
lock=open('/run/lock/oai-ue-native.lock','a')
fcntl.flock(lock,fcntl.LOCK_EX)
name='oai_ue_native'
lab=ip.ip_network('12.1.1.0/24')

def call(args,optional=False,text=None):
    p=subprocess.run(args.split(),input=text,text=True,capture_output=True)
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
    # Record only native, locally generated probes. The UPF copy needs its own conntrack zone.
    return '''table ip oai_ue_native {
 set baidu { type ipv4_addr; elements = { TARGETS } }
 set probes { typeof ip daddr . icmp id; flags dynamic,timeout; timeout 45s; size 128; }
 chain sent {
  type filter hook output priority raw; policy accept;
  oifname "wwan0" meta skuid UID ip saddr UEIP ip daddr @baidu icmp type echo-request update @probes { ip daddr . icmp id timeout 45s } counter
 }
 chain tagged {
  type filter hook prerouting priority raw; policy accept;
  iifname "tun0" ip saddr UEIP icmp type echo-request ip daddr . icmp id @probes counter ct zone set 45242
  iifname "ens13f0" ip daddr 10.128.157.241 icmp type echo-reply ip saddr . icmp id @probes counter ct zone set 45242
 }
 chain transit {
  type filter hook forward priority filter; policy accept;
  iifname "tun0" oifname "ens13f0" ip saddr UEIP ct zone 45242 icmp type echo-request ip daddr . icmp id @probes counter accept
  iifname "ens13f0" oifname "tun0" ip daddr UEIP ct zone 45242 ct state established icmp type echo-reply ip saddr . icmp id @probes counter accept
  iifname { "tun0", "ens13f0" } counter drop
 }
 chain post {
  type nat hook postrouting priority srcnat; policy accept;
  iifname "tun0" oifname "ens13f0" ip saddr UEIP ct zone 45242 ip daddr @baidu icmp type echo-request counter snat to 10.128.157.241
 }
}
'''.replace('UEIP',ue).replace('TARGETS',', '.join(targets)).replace('UID',str(uid))

def persist(s):
    tmp=state.with_suffix('.new')
    tmp.write_text(json.dumps(s)); tmp.replace(state)

def rules(ue):
    return [f'pref 980 iif lo from {ue}/32 lookup 5242', f'pref 981 iif ens13f0 to {ue}/32 lookup 5242']

def rollback(s,restore=True):
    u=s['ip']
    for k in ['tun0.forwarding','ens13f0.forwarding','tun0.accept_local','wwan0.rp_filter','tun0.rp_filter']:
        if k in s['saved'] and Path('/proc/sys/net/ipv4/conf/'+k.replace('.','/')).exists():
            setval(k,s['saved'][k])
    if 'table ip '+name in tables():call('nft delete table ip '+name)
    for r in rules(u):call('ip -4 rule del '+r,True)
    for dst,dev in [('default','wwan0'),(u+'/32','tun0')]:
        call('ip -4 route del table 5242 '+dst+' dev '+dev,True)
    if s['local0']:
        r=call('ip -4 rule')
        if not re.search(r'^0:\s+from all lookup local$',r,re.M):call('ip -4 rule add pref 0 lookup local')
        call('ip -4 rule del pref 1001 lookup local',True)
    if Path('/sys/class/net/wwan0').exists():
        if s['cidr'] in addr():call('ip -4 addr del '+s['cidr']+' dev wwan0')
        check(s['cidr'] not in addr(), 'wwan0 仍有本次 UE 地址: '+s['cidr'])
        if restore and s['master']=='oai-ue' and not link().get('master'):
            call('ip link set wwan0 master oai-ue')
        if restore and s['old']:
            call('ip -4 addr replace '+s['old']+' dev wwan0')
            if s.get('oldgw'):call('ip -4 route replace table 5241 default via '+s['oldgw']+' dev wwan0')
    state.unlink(missing_ok=True)

def verify(u,dst):
    checks=[(dst+' from '+u,'dev wwan0'),(dst+' from '+u+' iif tun0','dev ens13f0'),(u+' from '+dst+' iif ens13f0','dev tun0'),(u+' from '+dst+' iif wwan0','local '+u),(dst,'dev ens13f0')]
    for query,want in checks:
        out=call('ip -4 route get '+query)
        check(want in out,'选路检查失败: '+out)

def apply(cidr,gw,targets):
    a=ip.ip_interface(cidr); g=ip.ip_address(gw); u=str(a.ip)
    check(a.network.subnet_of(lab) and a.ip not in (g,lab[1],lab[0],lab[-1]) and g in a.network,'无效实验网地址')
    check(targets and all(ip.IPv4Address(d).is_global for d in targets),'百度解析结果无效')
    uid=int(os.environ['SUDO_UID']); check(uid>0,'用普通用户执行 UE 脚本')
    check('inet 10.128.157.241/' in call('ip -4 addr show dev ens13f0'),'主机地址不匹配')
    check('inet 12.1.1.1/24' in call('ip -4 addr show dev tun0'),'UPF 未就绪')
    check('table ip oai_lab_baidu' not in tables(),'请先退出旧版 UE 子终端')
    check('dev ens13f0' in call('ip -4 route get '+targets[0]),'主机出口已变化')
    if state.exists():
        s=json.loads(state.read_text())
        if s['cidr']==cidr and s['gateway']==gw and s['uid']==uid and addr()==[cidr] and 'table ip '+name in tables():
            try:
                verify(u,targets[0])
                call('nft -f -',text='flush set ip '+name+' baidu\nadd element ip '+name+' baidu { '+', '.join(targets)+' }\n')
                return
            except RuntimeError:pass
        rollback(s,False)
    check(val('all.forwarding')==val('tun0.forwarding')==val('ens13f0.forwarding')=='0','已有独立转发配置，未覆盖')
    check('table ip '+name not in tables(),'同名 nft 表已存在')
    r=call('ip -4 rule'); local0=bool(re.search(r'^0:\s+from all lookup local$',r,re.M))
    if local0:check(not re.search(r'^1001:',r,re.M),'规则 1001 已占用')
    else:check(re.search(r'^1001:\s+from all lookup local$',r,re.M),'非预期的 local 策略顺序')
    check(not re.search(r'^(980|981):|lookup 5242\b',r,re.M) and not call('ip -4 route show table 5242',True),'5242 或优先级 980/981 已占用')
    master=link().get('master',''); old=addr()
    check(master in ('','oai-ue') and len(old)<=1 and all(ip.ip_interface(x).ip in lab for x in old),'wwan0 有其他用途')
    prev=re.search(r'^default via (\S+) dev wwan0',call('ip -4 route show table 5241',True)) if master else None
    spec=nft(u,targets,uid);call('nft --check -f -',text=spec)
    change={'tun0.forwarding':'1','ens13f0.forwarding':'1','tun0.accept_local':'1'}
    for iface in ('wwan0','tun0'):
        if max(int(val('all.rp_filter')),int(val(iface+'.rp_filter')))==1:change[iface+'.rp_filter']='2'
    s=dict(ip=u,cidr=cidr,gateway=gw,master=master,old=old[0] if old else '',oldgw=prev[1] if prev else '',local0=local0,uid=uid,saved={k:val(k) for k in change})
    persist(s)
    try:
        if old:call('ip -4 addr del '+old[0]+' dev wwan0')
        if master:call('ip link set dev wwan0 nomaster')
        call('ip link set dev wwan0 up')
        call('ip -4 addr add '+cidr+' dev wwan0 noprefixroute')
        check(cidr in addr(), 'wwan0 未配置获配的 IPv4: '+cidr)
        call(f'ip -4 route add table 5242 {u}/32 dev tun0')
        # A raw-IP modem has a single peer. Its reported gateway can also be the local UPF.
        wwan=link()
        if 'POINTOPOINT' in wwan.get('flags',[]) and wwan.get('link_type')=='none':
            call(f'ip -4 route add table 5242 default dev wwan0 scope link src {u}')
        else:
            call(f'ip -4 route add table 5242 default via {gw} dev wwan0 onlink src {u}')
        if local0:
            call('ip -4 rule add pref 1001 lookup local');call('ip -4 rule del pref 0 lookup local')
        for x in rules(u):call('ip -4 rule add '+x)
        call('nft -f -',text=spec)
        for k,v in change.items():setval(k,v)
        verify(u,targets[0])
    except BaseException:
        rollback(s);raise

if __name__=='__main__':
    if sys.argv[1]=='down':
        if state.exists():rollback(json.loads(state.read_text()),False)
    else:apply(sys.argv[1],sys.argv[2],sys.argv[3:])
