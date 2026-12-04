#!/usr/bin/env python3
"""Independently inspect retained native snapshots and buffered successors.

This evidence oracle reads actual production UDP observations after qualification
tests finish. It verifies complete auxiliary loops, definition coverage, native
cuts and post-cut level/RptSeq application. Adversarial missing/epoch/capacity
cases refuse before returning a view. It is not an engine decoder or C7 service.
"""
import copy
import json
from pathlib import Path
import sys

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'tools'))
import cme_layout
from shared.migrate_native_archive import reindex


def require(value,code):
    """Refuse incomplete or inconsistent retained protocol evidence with a named reason."""
    if not value:raise ValueError(code)


def loops(rows):
    """Require complete unique-security snapshot loops at one frozen native cut each."""
    result=[];pending={};cut=None;total=None
    for row in rows:
        total=row['TotNumReports'] if total is None else total
        cut=row['LastMsgSeqNumProcessed'] if cut is None else cut
        require(total==row['TotNumReports'] and cut==row['LastMsgSeqNumProcessed'],'INCONSISTENT_LOOP')
        require(row['SecurityID'] not in pending,'DUPLICATE_SNAPSHOT_REPORT')
        pending[row['SecurityID']]=row
        if len(pending)==total:
            result.append((cut,pending));pending={};cut=total=None
    require(not pending and result,'MISSING_SNAPSHOT_REPORT')
    return result


def install(reports,definitions,epoch,expected_epoch=1):
    """Build a local candidate only after complete definition/snapshot scope admission."""
    require(epoch==expected_epoch,'EPOCH_MISMATCH')
    require(set(reports)==set(definitions),'MISSING_DEFINITION')
    books={};sequences={}
    for security,row in reports.items():
        sequences[security]=row['RptSeq'];books[security]={kind:[] for kind in '01EF'}
        for entry in row['NoMDEntries']:
            kind=entry['MDEntryType'];require(kind in books[security],'UNSUPPORTED_ENTRY')
            require(entry['MDPriceLevel']==len(books[security][kind])+1,'SNAPSHOT_LEVEL')
            books[security][kind].append((entry['MDEntryPx'],entry['MDEntrySize']))
    return books,sequences


def successors(packets,cut,books,sequences,descriptor,limit):
    """Apply only contiguous complete native events from bounded post-cut buffers."""
    require(len(packets)<=limit,'BUFFER_OVERFLOW')
    staged=copy.deepcopy(books);reports=dict(sequences);next_packet=cut+1;closed=True
    for sequence,payload in packets:
        require(sequence==next_packet,'MISSING_INCREMENTAL_PACKET');next_packet+=1
        _,_,messages=cme_layout.decode(payload,descriptor)
        for template,body in messages:
            closed=bool(body['MatchEventIndicator']&128)
            if template==30:continue
            require(template in (46,48),'UNSUPPORTED_MATERIAL')
            for entry in body['NoMDEntries']:
                security=entry['SecurityID']
                require(security in staged and entry['RptSeq']==reports[security]+1,'MISSING_INSTRUMENT_REPORT')
                reports[security]=entry['RptSeq']
                if template==48:continue
                side=staged[security][entry['MDEntryType']];at=entry['MDPriceLevel']-1
                action=entry['MDUpdateAction'];level=(entry['MDEntryPx'],entry['MDEntrySize'])
                if action==0:
                    require(0<=at<=len(side),'INSERT_LEVEL');side.insert(at,level)
                else:
                    require(0<=at<len(side) and side[at][0]==level[0],'EXISTING_LEVEL')
                    if action==1:side[at]=level
                    else:require(action==2,'UNSUPPORTED_OPERATION');side.pop(at)
    require(closed,'MISSING_EVENT_END')
    return staged,reports


def refuses(action,code):
    """Check a named invalid input without publishing its provisional local candidate."""
    try:action()
    except ValueError as error:
        require(str(error)==code,'WRONG_REFUSAL:'+str(error));return
    raise AssertionError('accepted '+code)


def main():
    """Compare actual SBE/ALRC cuts and exercise missing-data refusal boundaries."""
    evidence=ROOT/'evidence/catalog-contract-v2'
    descriptor=json.loads((ROOT/'marketlab/cme-mdp3-v13.json').read_bytes())
    manifest=json.loads((ROOT/'scenarios/catalog-contract-v2/publisher/run-manifest.json').read_bytes())
    observations=[json.loads(line) for line in (evidence/'native-live-observations.jsonl').read_bytes().splitlines()]
    indexed,raw=reindex(observations,manifest,descriptor);streams={}
    for physical in indexed['observations']:
        key=(physical['channel_id'],int(physical['packet_sequence']))
        begin=int(physical['raw_offset']);payload=raw[begin:begin+int(physical['length'])]
        streams.setdefault(key[0],{}).setdefault(key[1],payload)
    definitions={};snapshots={}
    for channel in (101,103):
        definitions[channel]={};rows=[]
        for _,payload in sorted(streams[channel+100].items()):
            for _,body in cme_layout.decode(payload,descriptor)[2]:definitions[channel][body['SecurityID']]=body
        previous=None
        for sequence,payload in sorted(streams[channel+200].items()):
            require(previous is None or sequence==previous+1,'SNAPSHOT_PACKET_GAP');previous=sequence
            for template,body in cme_layout.decode(payload,descriptor)[2]:
                require(template==52,'SNAPSHOT_TEMPLATE');rows.append(body)
        snapshots[channel]=loops(rows)
        require(len(snapshots[channel])>=2,'SECOND_LOOP_MISSING')
    recovered=json.loads((evidence/'native-live-observations.jsonl.recovery.json').read_bytes())
    require(recovered['cut']==snapshots[101][-1][0],'ALRC_CUT_MISMATCH')
    # The opening CL snapshot precedes the actual TCP IOC. Its complete native
    # successor contains the fill and depletion, independently of later snapshots.
    cut,reports=snapshots[101][0]
    books,sequences=install(reports,definitions[101],1)
    buffered=sorted((sequence,payload) for sequence,payload in streams[101].items() if sequence>cut)
    require(buffered,'POST_CUT_SUCCESSOR_MISSING')
    final,_=successors(buffered,cut,books,sequences,descriptor,len(buffered))
    # The IOC consumes the actual five-lot CL quote. A recovered view plus its
    # buffered successor must reach the same empty book as the later snapshot.
    require(all(not side for instrument in final.values() for side in instrument.values()),'IOC_DEPLETION')
    final_snapshot,_=install(snapshots[101][-1][1],definitions[101],1)
    require(final==final_snapshot,'BUFFERED_VIEW_DIFFERS_FROM_FROZEN_SNAPSHOT')
    require(not recovered['snapshot']['direct_depth'] and not recovered['snapshot']['implied_depth'],
            'ALRC_BOOK_DIFFERS_FROM_FROZEN_SNAPSHOT')
    state_names={17:'OPEN',2:'HALTED',4:'CLOSED'}
    for state in recovered['snapshot']['states']:
        security=int.from_bytes(bytes.fromhex(state['instrument_id'])[8:],'little')
        require(state['normalized_state']==state_names[snapshots[101][-1][1][security]['MDSecurityTradingStatus']],
                'ALRC_STATE_DIFFERS_FROM_FROZEN_SNAPSHOT')
    for instrument_cut in recovered['snapshot']['instrument_cuts']:
        security=int.from_bytes(bytes.fromhex(instrument_cut['instrument_id'])[8:],'little')
        require(int(instrument_cut['instrument_sequence'])==snapshots[101][-1][1][security]['RptSeq'],
                'ALRC_REPORT_SEQUENCE_DIFFERS_FROM_SNAPSHOT')
    missing=copy.deepcopy(reports);missing.pop(next(iter(missing)))
    refuses(lambda:loops(list(missing.values())),'MISSING_SNAPSHOT_REPORT')
    definitions_missing=dict(definitions[101]);definitions_missing.pop(next(iter(definitions_missing)))
    refuses(lambda:install(reports,definitions_missing,1),'MISSING_DEFINITION')
    refuses(lambda:install(reports,definitions[101],2),'EPOCH_MISMATCH')
    refuses(lambda:successors(buffered,cut,books,sequences,descriptor,len(buffered)-1),'BUFFER_OVERFLOW')
    refuses(lambda:successors(buffered,cut-1,books,sequences,descriptor,len(buffered)),'MISSING_INCREMENTAL_PACKET')
    stale=dict(sequences);security=next(k for k in stale if any(books[k].values()));stale[security]-=1
    refuses(lambda:successors(buffered,cut,books,stale,descriptor,len(buffered)),'MISSING_INSTRUMENT_REPORT')
    result=dict(result='PASS',source='actual production native UDP/ALRC captures',sbe_alrc_cut=recovered['cut'],opening_snapshot_cut=cut,
        buffered_successor_packets=len(buffered),refusals=['MISSING_SNAPSHOT_REPORT','MISSING_DEFINITION','EPOCH_MISMATCH','BUFFER_OVERFLOW','MISSING_INCREMENTAL_PACKET','MISSING_INSTRUMENT_REPORT'],engine_native_consumption=False)
    (evidence/'native-recovery-inspection.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result))


if __name__=='__main__':main()
