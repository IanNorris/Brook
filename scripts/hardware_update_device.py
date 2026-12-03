#!/usr/bin/env python3
"""One boot-pinned remote maintenance update with durable receipts.

Existing output directories are never reused. On any error inspect receipt.json
and the SAME hw_job / hw_power request IDs; do not blindly rerun this command.
Activation and restart each require an explicit flag. Restart verification also
requires the payload ID embedded in the new initrd. This supports kernel/initrd
only; it does not write the application image or a whole USB raw image.
"""
import argparse,json,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/'tools'),str(ROOT/'tools/vm_bridge')]
from hardware_update_workflow import UpdateRun,power_blocker_summary
from hardware import Hardware
from dell_recovery_lock import inhibit_recovery

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--session',required=True);p.add_argument('--key-file',type=Path,required=True)
    p.add_argument('--kernel',type=Path,required=True);p.add_argument('--initrd',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True);p.add_argument('--port',type=int,default=1235)
    p.add_argument('--activate',action='store_true');p.add_argument('--restart',action='store_true')
    p.add_argument('--expected-payload-id')
    p.add_argument('--boot-timeout-s',type=int,default=120,help='Observe the same restart for 1..900s; a timeout never retries it')
    p.add_argument('--helper',choices=['usb','system'],default='usb',help='System checks the running receiver before launching it.')
    p.add_argument('--first-slot-aware-install',metavar='BOOT_ID',
        help='Verify RECOVERY/BOOTSTAT.BIN is absent or empty on this boot. Install the first '
             'slot-aware pair on the old loader, then install the new loader and verify both slots before provisioning slot health.')
    p.add_argument('--three-slots',action='store_true',help='Require a boot and disk admitted to the three-slot workflow')
    p.add_argument('--catalog-metadata', nargs=4, metavar=('NAME', 'TAG', 'COMMIT', 'BUILD_EPOCH'),
                   help='Require the Dell catalog receiver and specify the checked pair metadata')
    p.add_argument('--pace-bytes-per-second',type=int,help='Optional Linux TCP pacing cap for the upload')
    p.add_argument('--next-operator-key-file',type=Path)
    p.add_argument('--next-operator-policy',help='Expected SHA-256 of the next canonical v3 public key list')
    p.add_argument('--next-build-id',help='Expected embedded kernel build ID')
    a=p.parse_args()
    if any((a.next_operator_key_file,a.next_operator_policy,a.next_build_id)):
        if not all((a.next_operator_key_file,a.next_operator_policy,a.next_build_id)):
            p.error('Next-image v3 verification requires its operator key, policy digest and build ID')
        next_v3={'operator_key_file':str(a.next_operator_key_file.absolute()),
                 'policy_sha256':a.next_operator_policy, 'build_id':a.next_build_id}
    else:
        next_v3=None
    bridge = Hardware()
    target = bridge.load_session(a.session)
    run=UpdateRun(bridge,a.output)
    try:
        with bridge.activity(a.session, 'hw_deploy', 'Deploy boot pair') as operation, inhibit_recovery(target['host'], target['port']):
            result=run.execute(a.session,a.key_file,a.kernel,a.initrd,
                a.activate,a.restart,a.expected_payload_id,a.port,a.boot_timeout_s,a.helper,a.pace_bytes_per_second,
                first_slot_aware_install=a.first_slot_aware_install,next_v3=next_v3,three_slots=a.three_slots,catalog_metadata=a.catalog_metadata)
            if operation is not None:
                operation.observe(result)
    except Exception as error:
        receipt=run.receipt
        summary={'state':receipt.get('state','not_started'),'last_stage':receipt.get('last_stage'),'error':str(error),
                 'receipt':str(a.output.resolve()/'receipt.json') if receipt else None,
                 'transaction_id':receipt.get('transaction_id'),'power_request_id':receipt.get('power_request_id')}
        if 'power' in receipt:
            power=receipt['power']
            summary['power']={k:power.get(k) for k in ('state','stage','status','blocker_count','blockers','next_signal_ms') if k in power}
            summary['power_summary']=power_blocker_summary(power)
        print(json.dumps(summary,indent=2))
        sys.exit(1)
    print(json.dumps({'state':result['state'],'receipt':str(a.output.resolve()/'receipt.json'),
        'session':result.get('new_session',a.session),'transaction_id':result['transaction_id']},indent=2))
if __name__=='__main__':main()
