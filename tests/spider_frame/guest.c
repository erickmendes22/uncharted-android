// Synthetic freestanding x86-64 scene traversal. No game code or game data.
// One work item visits linked object metadata and updates a transform.
// Render batches also emit descriptors. The same kernel runs natively as
// an integer and FP correctness oracle before measuring the translated code.
typedef unsigned U;
typedef unsigned long long Q;
typedef struct {
    U child, sibling, material, flags;
    float pos[4], velocity[4], bounds[4];
    U data[16];
} Node;
typedef struct { U header[16], descriptors[48]; } Packet;
typedef void (*Publish)(U,U);
_Static_assert(sizeof(Node)==128 && sizeof(Packet)==256,"layout");

__attribute__((section(".entry")))
Q scene(Node *nodes, Packet *out, U draws, U visits, U role, Publish publish) {
    U hash=0x1234abcdu, next=37, visible=0, last=0;
    for(U draw=0;draw<draws;draw++) {
        Packet *p=out+draw;
        U id=(draw*17+next)&32767;
        for(U k=0;k<visits;k++) {
            Node *n=nodes+id;
            U flags=n->flags;
            U material=n->material;
            U key=(flags>>24)&15;
            U attr=n->data[key];
            float d=0;
            for(U a=0;a<4;a++) {
                float v=n->pos[a]+n->velocity[a]*0.125f;
                if(v>128.0f) v-=128.0f;
                n->pos[a]=v;
                d+=v*n->bounds[a];
            }
            U depth=(U)d;
            if(role) {
                if(depth<300 || (flags&4)) {
                    visible++;
                    p->descriptors[(key<<1)]=material;
                    p->descriptors[(key<<1)+1]=depth^attr;
                    last=id;
                }
                hash=(hash<<5)+(hash>>2)+material+(depth^attr);
            } else {
                U value=(attr+depth)^(flags>>5);
                n->flags=(flags&0xff000000u)|(value&0xffffffu);
                n->data[key]=value;
                hash=(hash^value)*16777619u;
                last+=flags;
            }
            id=((attr&1) ? n->child : n->sibling);
        }
        next=id;
        p->header[0]=hash; p->header[1]=visible;
        p->header[2]=last; p->header[3]=draw;
        for(U k=0;k<12;k++) p->header[k+4]=nodes[(id+k)&32767].data[k]^hash;
        if(role && (draw%12==11 || draw+1==draws)) publish(draw+1,hash);
    }
    return ((Q)hash<<32)|(last^visible);
}
