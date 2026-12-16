"""Build unaudited v2 layout metadata from the pinned retained byte descriptor.

Descriptor transformation is not source acquisition or an independent byte audit.
All source offsets are preserved, gaps become explicit padding, and capabilities
remain DECLARED until actual audit/implementation evidence authorizes promotion.
"""
import copy
import hashlib
import json

SUPPORTED=(30,46,48,52,54,56)
WIDTHS=dict(char=1,int8=1,uint8=1,int16=2,uint16=2,int32=4,uint32=4,int64=8,uint64=8)


def fields_and_padding(fields,block):
    """Preserve every declared field and prove exact byte coverage with explicit gaps."""
    result=[];occupied=set()
    for f in fields:
        start=f['offset'];end=start+WIDTHS[f['type']]*f['length']
        assert 0<=start<=end<=block and not occupied.intersection(range(start,end))
        occupied.update(range(start,end))
        item=dict(name=f['name'],offset=start,primitive=f['type'],length=f['length'],
                  presence='OPTIONAL' if 'null' in f else 'REQUIRED',semantic=f['name'])
        if 'null' in f:item['null']=str(f['null'])
        if 'exponent' in f:item['exponent']=f['exponent']
        result.append(item)
    padding=[];i=0
    while i<block:
        if i in occupied:i+=1;continue
        first=i
        while i<block and i not in occupied:i+=1
        padding.append(dict(offset=first,length=i-first))
    return result,padding


def manifest(descriptor_bytes,byte_reference):
    """Produce exact six-template metadata, retaining the acquisition/audit distinction."""
    assert hashlib.sha256(descriptor_bytes).hexdigest()=='7e5b4c7607c3f3f830e6070209463fe7bffaf055311e2f1605e7134fe19f0eff'
    source=json.loads(descriptor_bytes);layouts=[]
    for template in SUPPORTED:
        m=source['messages'][str(template)]
        fields,padding=fields_and_padding(m['fields'],m['block_length'])
        groups=[]
        for g in m['groups']:
            gf,gp=fields_and_padding(g['fields'],g['block_length'])
            groups.append(dict(name=g['name'],entry_block_length=g['block_length'],
                dimension_length=g['count_offset']+1,block_length_offset=0,block_length_width=2,
                count_offset=g['count_offset'],count_width=1,max_count=255,fields=gf,padding=gp))
        layouts.append(dict(schema_id=1,schema_version=13,template_id=template,block_length=m['block_length'],
            fields=fields,groups=groups,padding=padding,
            packet_framing='LE MsgSeqNum:u32@0 SendingTime:u64@4; 12 bytes; maximum payload1420',
            message_framing='LE MsgSize:u16@0 blockLength:u16@2 templateId:u16@4 schemaId:u16@6 version:u16@8; MsgSize includes header',
            event_end_semantics='Incremental MatchEventIndicator bit7 closes one complete event; auxiliary loops retain independent sequence domains',
            book_operation_mapping=[dict(source_action=str(n),normalized_action=action,zero_quantity_permitted=n==2)
                for n,action in enumerate(['INSERT_RANK','CHANGE_RANK','DELETE_RANK'])] if template==46 else []))
    def support(feature):
        """Declare only this binary-specific feature without fabricating test evidence."""
        return dict(state='DECLARED',feature=feature,version='2',test_references=[])
    provenance=copy.deepcopy(source['source']);provenance['length']=str(provenance['length'])
    provenance.update(retrieval_status='NOT_ACQUIRED',retrieval_utc='UNKNOWN')
    return dict(manifest_version=2,format='CME_MDP3_V13_LAB',layout_id='CME-MDP3-S1-V13-ATLAS-LAB-1',
        schema_id=1,schema_version=13,source=provenance,byte_layout=byte_reference,
        publisher=support('cme-mdp3-publisher'),engine_decoder=support('cme-mdp3-engine-decoder'),
        enabled_publication_channels=[],enabled_engine_channels=[],supported_templates=list(SUPPORTED),
        required_semantics=['DEFINITIONS_LISTED_LEGS','EXPLICIT_MBP','IMPLIED_MBP','TRADES','SECURITY_STATE','SNAPSHOT_RECOVERY_CUTS'],
        layouts=layouts,unsupported_template_policy='INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL',harmless_skip_templates=[],audited=False)


def decode(packet, descriptor):
    """Independently validate the bounded publisher subset and consume every byte.

    This inspection boundary never installs trading state. Unknown material
    templates and nonempty order groups fail even when a descriptor names them.
    """
    import struct
    if not 12 <= len(packet) <= 1420:
        raise ValueError('NATIVE_PACKET_BOUND')
    sequence,utc=struct.unpack_from('<IQ',packet)
    if not sequence:raise ValueError('NATIVE_SEQUENCE_ZERO')
    rows=[];at=12
    while at<len(packet):
        if at+10>len(packet):raise ValueError('NATIVE_MESSAGE_LENGTH')
        size,block,template,schema,version=struct.unpack_from('<5H',packet,at)
        if size<10 or at+size>len(packet):raise ValueError('NATIVE_MESSAGE_LENGTH')
        if template not in SUPPORTED or schema!=1 or version!=13:
            raise ValueError('NATIVE_UNSUPPORTED_MATERIAL')
        layout=descriptor['messages'][str(template)]
        if block!=layout['block_length']:raise ValueError('NATIVE_ROOT_LENGTH')
        body=packet[at+10:at+size];pos=block
        if len(body)<block:raise ValueError('NATIVE_ROOT_LENGTH')
        groups=[]
        for group in layout['groups']:
            dimensions=group['count_offset']+1
            if pos+dimensions>len(body):raise ValueError('NATIVE_DIMENSION_LENGTH')
            length=int.from_bytes(body[pos:pos+2],'little')
            count=body[pos+group['count_offset']]
            if length!=group['block_length'] or pos+dimensions+count*length>len(body):
                raise ValueError('NATIVE_GROUP_LENGTH')
            if group['name']=='NoOrderIDEntries' and count:
                raise ValueError('NATIVE_UNSUPPORTED_ORDER_GROUP')
            groups.append((group['name'],count))
            pos+=dimensions+count*length
        if pos!=len(body):raise ValueError('NATIVE_UNCONSUMED_BYTES')
        rows.append(dict(template=template,offset=at,length=size,groups=groups,body=body))
        at+=size
    return sequence,utc,rows


def audit_source(source, descriptor_bytes):
    """Prove the retained XML identity and independently rederive the exact descriptor.

    Successful provenance audit is necessary but does not mark a publisher TESTED;
    independently reviewed byte vectors and actual socket acceptance remain gates.
    """
    from cme_layout import derive
    expected=json.loads(descriptor_bytes)
    if len(source)!=146935 or hashlib.sha256(source).hexdigest()!='f45ebadf65ccb1a2d416f00ee755480072ecff030970cc170a78540541d78d60':
        raise ValueError('NATIVE_SOURCE_IDENTITY')
    if derive(source)!=expected:raise ValueError('NATIVE_DESCRIPTOR_SOURCE_MISMATCH')
    return dict(source_sha256=hashlib.sha256(source).hexdigest(),descriptor_sha256=hashlib.sha256(descriptor_bytes).hexdigest(),
                templates=list(SUPPORTED),audit='SOURCE_DESCRIPTOR_EQUAL',publisher_qualified=False)
