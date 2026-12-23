"""Phase-3 console steps on the stick (work package D). Reads the PC's state only; no routes are set by hand.

  python p3steps.py --mac M state   OUT   console: boot lines, st (HEALTH / DHCPS / MTU)
  python p3steps.py --mac M on121   OUT   mtu 1280 (RAM), route 121 (soft re-plug); waits for the host's route
  python p3steps.py --mac M off     OUT   mtu 0, route none (soft re-plug); waits until the route is gone
"""
import argparse, json, pathlib, sys, time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import board as dboard          # noqa: E402
import hwtest                   # noqa: E402

ST = ('HEALTH', 'FWD', ' MTU ', 'DHCPS', 'NAPT', 'USB', 'LWIP')


def if_state(mac):
    ad = hwtest.adapter(mac)
    alias = ad.get('alias')
    mtu = hwtest.ps(f"(Get-NetIPInterface -InterfaceAlias '{alias}' -AddressFamily IPv4).NlMtu") if alias else None
    route = hwtest.ps(f"Find-NetRoute -RemoteIPAddress {hwtest.PEER} -EA SilentlyContinue | Where-Object NextHop | "
                      "Select-Object -First 1 | ForEach-Object { $_.DestinationPrefix + ' via ' + $_.NextHop + "
                      "' if ' + $_.InterfaceAlias }")
    return {'adapter': ad, 'nl_mtu': mtu, 'route_to_peer': route}


def st(con):
    out = []
    for p in ST:
        out += con.grab('st', p, 1.5)
    return out


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('what', choices=['state', 'on121', 'off'])
    a.add_argument('out')
    o = a.parse_args()
    mac, out = dboard.norm(o.mac), pathlib.Path(o.out)
    out.mkdir(parents=True, exist_ok=True)
    con = hwtest.Console(mac, out / 'console.log')
    res = {'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'what': o.what}
    try:
        if con.wait_for('[hwtest] console', 15)[0] is None:
            res['error'] = 'console not found'
            return
        time.sleep(1.0)
        res['ready_line'] = con.wait_for('ready for forwarding', 60)[1]
        res['before'] = {'stick': st(con), 'pc': if_state(mac)}
        if o.what == 'on121':
            res['mtu_cmd'] = con.grab('mtu 1280', 'option 26', 1.5)
            m = con.mark()
            con.send('route 121')
            res['route_ready'] = hwtest.route_ready(40)
            con.wait_for('[hwtest] console', 20, m)
            time.sleep(4.0)
        elif o.what == 'off':
            res['mtu_cmd'] = con.grab('mtu 0', 'option 26', 1.5)
            m = con.mark()
            con.send('route none')
            end = time.time() + 40
            while time.time() < end and '100.64.0.0/10' in (if_state(mac)['route_to_peer'] or ''):
                time.sleep(0.5)
            con.wait_for('[hwtest] console', 20, m)
            time.sleep(4.0)
        if o.what != 'state':
            res['after'] = {'stick': st(con), 'pc': if_state(mac)}
    finally:
        con.close()
        (out / 'summary.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')
        print(json.dumps(res, indent=1, ensure_ascii=False))


if __name__ == '__main__':
    main()
