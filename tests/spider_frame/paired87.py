"""CPU simulation of measured co-residency, with sensitivity and no-collision controls.
Only the old executable is used to choose loop counts. No GPU duration is claimed.

0.2.87, ARM64 Linux Actions 52657748999. With the two threads initially on
the same CPU and 50% of Main work preceding Render, the paired medians
saved 4.164/4.157 ms at 2023 draws and 4.832/4.839 at 2525. At 1604 draws
they saved 3.299/3.304. Without co-residency the median changes were within
0.01 ms. These are steady-state CPU scenarios. They model placement after
the contention gate and do not predict the relative speed of phone cores."""
import subprocess,statistics as st,sys
exe=sys.argv[1]
def run(name,d,n,serial,policy,mode,counts):
    out=subprocess.check_output([exe+name,*map(str,[d,5000,n,serial,policy,mode,*counts])],timeout=25,text=True)
    row=next(line.split() for line in out.splitlines() if line.startswith('RESULT '))
    return row[1],*map(float,row[2:])
def cases(d,target):
    counts=[6000000,4500,3050,4250]
    for _ in range(2):
        cpu=run('old',d,16,25,0,0,counts)[2:6]
        counts=[max(1,round(k*t/v)) for k,t,v in zip(counts,target,cpu)]
    print('calibration',d,counts,target,flush=True)
    for serial,old,new,mode in [(25,0,1,2),(50,0,1,2),(25,0,1,0),(25,2,2,2),(25,0,0,2)]:
        pairs=[]
        for i in range(8 if old==0 and new==1 else 4):
            args=[('old',old,0),('new',new,mode)]
            if i%2:args.reverse()
            a,b=[run(v,d,40,serial,place,m,counts) for v,place,m in args]
            if i%2:a,b=b,a
            assert a[0]==b[0]
            pairs.append([a[1],b[1],a[1]-b[1],a[6]-b[6],a[7]-b[7],*a[2:6],*b[2:6]])
        print('pair',d,serial,old,new,mode,'ref next gain tail worst cpu0 cpu1',
              *[round(st.median(t),3) for t in zip(*pairs)],'samples',[round(x[2],2) for x in pairs],flush=True)
for d,cpu in [(2023,[8.05,12.88,7.75,10.36]),(2525,[9.34,16.19,12.52,12.90]),(1604,[6.33,11.17,6.14,8.22])]:
    cases(d,cpu)
