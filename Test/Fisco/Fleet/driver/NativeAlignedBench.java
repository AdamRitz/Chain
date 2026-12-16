import java.math.BigInteger;
import java.nio.file.*;
import java.nio.*;
import java.nio.channels.FileChannel;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;
import java.util.concurrent.locks.LockSupport;
import com.google.gson.Gson;
import com.google.gson.GsonBuilder;
import com.google.gson.JsonParser;
import org.fisco.bcos.sdk.jni.utilities.tx.TransactionBuilderJniObj;
import org.fisco.bcos.sdk.v3.BcosSDK;
import org.fisco.bcos.sdk.v3.client.Client;
import org.fisco.bcos.sdk.v3.model.TransactionReceipt;
import org.fisco.bcos.sdk.v3.model.callback.TransactionCallback;
import org.fisco.bcos.sdk.demo.contract.ParallelOk;
import org.fisco.bcos.sdk.demo.contract.DagTransfer;

/** Successful committed transfers, prepared signatures, monotonic timing. */
public class NativeAlignedBench {
    static final BigInteger INITIAL = BigInteger.valueOf(1_000_000_000L);
    static int USERS = 1024;
    static final int SAMPLE_HZ = Integer.parseInt(System.getenv().getOrDefault("FISCO_BENCH_SAMPLE_HZ", "20"));
    static final int SHARDS = Integer.parseInt(System.getenv().getOrDefault("FISCO_BENCH_SHARDS", "1"));
    static final int SHARD = Integer.parseInt(System.getenv().getOrDefault("FISCO_BENCH_SHARD", "0"));
    static final Gson JSON = new GsonBuilder().serializeNulls().setPrettyPrinting().create();
    static BcosSDK sdk;
    static Client client;
    static ParallelOk contract;
    static DagTransfer nativeContract;
    static boolean nativeMode;
    static String prefix;
    static int fundingReceiptQueries;
    static long Number(String value) {
        return value.startsWith("0x") ? Long.parseLong(value.substring(2),16) : Long.parseLong(value);
    }
    static String Name(int user) { return prefix + "-" + user; }
    static int GlobalIndex(int local) { return Math.addExact(Math.multiplyExact(local, SHARDS), SHARD); }
    static int From(int local) { return GlobalIndex(local) % USERS; }
    static String Hash(String signed) {
        try {return JsonParser.parseString(TransactionBuilderJniObj.decodeTransactionToJsonObj(signed))
            .getAsJsonObject().get("dataHash").getAsString();}
        catch(Exception e){throw new IllegalStateException(e);}
    }
    static boolean Success(TransactionReceipt receipt) {
        return receipt != null && receipt.getStatus() == 0 && (!nativeMode ||
            "0x0000000000000000000000000000000000000000000000000000000000000000".equals(receipt.getOutput()));
    }
    static Map<String,Object> Snapshot() {
        var count = client.getTotalTransactionCount().getTotalTransactionCount();
        var row = new LinkedHashMap<String,Object>();
        row.put("epoch_ms",System.currentTimeMillis());
        row.put("count",Number(count.getTransactionCount()));
        row.put("failed",Number(count.getFailedTransactionCount()));
        row.put("height",Number(count.getBlockNumber()));
        row.put("pending",client.getPendingTxSize().getPendingTxSize());
        return row;
    }
    static void Fund() throws Exception {
        CountDownLatch latch = new CountDownLatch((USERS + SHARDS - 1 - SHARD) / SHARDS);
        AtomicInteger failed = new AtomicInteger();
        for (int i=SHARD;i<USERS;i+=SHARDS) {
            TransactionCallback cb = new TransactionCallback() {
                public void onResponse(TransactionReceipt r) {
                    if (r.getStatus()!=0 || (nativeMode && nativeContract.getUserAddOutput(r).getValue1().signum()!=0)) failed.incrementAndGet();
                    latch.countDown();
                }
                public void onError(int code,String msg) { failed.incrementAndGet(); latch.countDown(); }
            };
            if (nativeMode) nativeContract.userAdd(Name(i),INITIAL,cb); else contract.set(Name(i),INITIAL,cb);
        }
        if (!latch.await(10,TimeUnit.SECONDS) || failed.get()!=0) {
            // Setup is outside the measured interval. Verify state when a push receipt is delayed.
            fundingReceiptQueries=(int)latch.getCount()+failed.get();
            AtomicInteger wrong=new AtomicInteger();ExecutorService verify=Executors.newFixedThreadPool(8);
            for(int i=SHARD;i<USERS;i+=SHARDS){int index=i;verify.submit(()->{
                try {
                    var balance=nativeMode?nativeContract.userBalance(Name(index)).getValue2():contract.balanceOf(Name(index));
                    if(!balance.equals(INITIAL))wrong.incrementAndGet();
                }catch(Exception e){wrong.incrementAndGet();}
            });}
            verify.shutdown();if(!verify.awaitTermination(120,TimeUnit.SECONDS)||wrong.get()!=0)
                throw new IllegalStateException("Funding state mismatch: "+wrong);
        }
    }
    static double Percentile(long[] data,double q) {
        return data.length==0 ? 0 : data[(int)Math.min(data.length-1,Math.ceil(q*data.length)-1)]/1e6;
    }
    // Map at record boundaries. Even 65536 maximum-size signed records fit in one ByteBuffer.
    static final int RECORDS_PER_PAGE = 65536;
    static ByteBuffer[] MapPrepared(FileChannel channel,long[] offsets,long length) throws IOException {
        ByteBuffer[] pages = new ByteBuffer[1+(offsets.length-1)/RECORDS_PER_PAGE];
        for (int page=0;page<pages.length;page++) {
            int start=page*RECORDS_PER_PAGE;
            long end=page+1==pages.length?length:offsets[start+RECORDS_PER_PAGE];
            pages[page]=channel.map(FileChannel.MapMode.READ_ONLY,offsets[start],end-offsets[start]);
        }
        return pages;
    }
    static String ReadPrepared(ByteBuffer[] pages,long[] offsets,int index) {
        int page=index/RECORDS_PER_PAGE;
        ByteBuffer view=pages[page].duplicate();
        view.position(Math.toIntExact(offsets[index]-offsets[page*RECORDS_PER_PAGE]));
        int size=view.getInt();if(size<=0||size>16384)throw new IllegalStateException("Invalid prepared record");
        byte[] encoded=new byte[size];view.get(encoded);return new String(encoded,StandardCharsets.US_ASCII);
    }
    static void CheckBalances(String[] args) throws Exception {
        sdk=BcosSDK.build(args[0]);client=sdk.getClient("group0");
        try {
            var key=client.getCryptoSuite().getCryptoKeyPair();
            nativeContract=DagTransfer.load("0x000000000000000000000000000000000000100c",client,key);
            prefix=args[2];USERS=Integer.parseInt(args[3]);
            BigInteger[] balances=new BigInteger[USERS];AtomicInteger invalid=new AtomicInteger();
            var before=Snapshot();ExecutorService workers=Executors.newFixedThreadPool(4);
            for(int i=0;i<USERS;i++){int index=i;workers.submit(()->{try {
                var value=nativeContract.userBalance(Name(index));
                if(value.getValue1().signum()!=0)throw new IllegalStateException("Native balance query failed");
                balances[index]=value.getValue2();
            }catch(Exception e){invalid.incrementAndGet();}});}
            workers.shutdown();boolean complete=workers.awaitTermination(90,TimeUnit.SECONDS);
            var after=Snapshot();
            Files.writeString(Paths.get(args[4]),JSON.toJson(Map.of("prefix",prefix,"users",USERS,
                "before",before,"after",after,"complete",complete,"errors",invalid.get(),"balances",balances)));
            if(!complete||invalid.get()!=0)throw new IllegalStateException("Balance audit incomplete");
        }finally{sdk.stopAll();}
    }
    public static void main(String[] args) throws Exception {
        if(args.length>1&&args[1].equals("balances")){CheckBalances(args);return;}
        if(args.length<6||!args[1].equals("native"))throw new IllegalArgumentException("Native workload required");
        // config mode rate warmupSeconds measureSeconds outputJSON
        Path output = Paths.get(args[5]); Files.createDirectories(output.toAbsolutePath().getParent());
        nativeMode = args[1].equals("native");
        int rate = Integer.parseInt(args[2]), warm = Integer.parseInt(args[3]), seconds = Integer.parseInt(args[4]);
        if(args.length>6)USERS=Integer.parseInt(args[6]);
        if(USERS<=0 || USERS%2!=0)throw new IllegalArgumentException("Use a positive even account count");
        int maxInflight=args.length>8?Integer.parseInt(args[8]):100000;
        boolean shortBudget=args.length>9 && args[9].equals("short-budget");
        int total = Math.multiplyExact(rate,warm+seconds);
        if(SHARDS<1 || SHARD<0 || SHARD>=SHARDS || SHARDS>USERS)
            throw new IllegalArgumentException("Invalid sender partition");
        prefix = System.getenv().getOrDefault("FISCO_BENCH_PREFIX",
            "bench"+System.currentTimeMillis()+"-"+UUID.randomUUID().toString().substring(0,8));
        var result = new LinkedHashMap<String,Object>();
        result.put("workload",args[1]); result.put("target_tps",rate); result.put("warmup_s",warm);
        result.put("measure_s",seconds); result.put("users",USERS); result.put("requested",total);
        result.put("prefix",prefix); result.put("presigned",true);
        result.put("shards",SHARDS);result.put("shard",SHARD);
        result.put("max_inflight",maxInflight);result.put("short_budget",shortBudget);
        sdk = BcosSDK.build(args[0]); client = sdk.getClient("group0");
        try {
            var key = client.getCryptoSuite().getCryptoKeyPair();
            if (nativeMode) {
                nativeContract=DagTransfer.load("0x000000000000000000000000000000000000100c",client,key);
                nativeContract.setEnableDAG(true);
                result.put("contract",nativeContract.getContractAddress());
                // The v1 executor's fresh genesis may omit the demo's test table.
                var status=nativeContract.userBalance("table-check").getValue1();
                if(status.equals(BigInteger.ONE.shiftLeft(256).subtract(BigInteger.valueOf(51406)))) {
                    var code=new org.fisco.bcos.sdk.v3.contract.precompiled.crud.KVTableService(client,key)
                        .createTable("dag_transfer","user_name","value");
                    if(code.getCode()!=0)throw new IllegalStateException("Create test table: "+code);
                    result.put("created_native_table",true);
                }
            } else {
                contract=ParallelOk.deploy(client,key,false); contract.setEnableDAG(false);
                result.put("solidity_parallel_abi",false);result.put("solidity_transaction_dag",false);
                result.put("contract",contract.getContractAddress());
            }
            Fund();
            result.put("funding_delayed_receipts",fundingReceiptQueries);
            // A fixed, explicitly bounded horizon keeps pre-signed long runs from expiring.
            // All normal SDK calls and node-side validity/signature checks remain enabled.
            int limitOffset=Integer.parseInt(System.getenv().getOrDefault("FISCO_BENCH_BLOCK_LIMIT_OFFSET","0"));
            BigInteger fixedBlockLimit=null;
            if(limitOffset!=0) {
                if(limitOffset<1 || limitOffset>4000)throw new IllegalArgumentException("Invalid signing horizon");
                fixedBlockLimit=client.getBlockNumber().getBlockNumber().add(BigInteger.valueOf(limitOffset));
                final BigInteger horizon=fixedBlockLimit;final Client delegate=client;
                Client signingClient=(Client)java.lang.reflect.Proxy.newProxyInstance(Client.class.getClassLoader(),new Class<?>[]{Client.class},
                    (proxy,method,parameters)->{
                        if(method.getName().equals("getBlockLimit") && method.getParameterCount()==0)return horizon;
                        try{return method.invoke(delegate,parameters);}
                        catch(java.lang.reflect.InvocationTargetException e){throw e.getCause();}
                    });
                nativeContract=DagTransfer.load("0x000000000000000000000000000000000000100c",signingClient,key);
                nativeContract.setEnableDAG(true);
            }
            result.put("fixed_block_limit",fixedBlockLimit);result.put("block_limit_offset",limitOffset);
            System.out.println("PREPARE "+total+" "+args[1]); System.out.flush();
            long prepareStart=System.nanoTime();
            String[] hashes = new String[total];long[] offsets=new long[total];
            Path preparedPath=output.resolveSibling("signed-transactions.bin");long preparedBytes=0;
            try(DataOutputStream spool=new DataOutputStream(new BufferedOutputStream(Files.newOutputStream(preparedPath)));
                BufferedWriter manifest=Files.newBufferedWriter(output.resolveSibling("transaction-hashes.jsonl"))) {
                for(int begin=0;begin<total;begin+=4096) {
                    final int first=begin,count=Math.min(4096,total-begin);String[] chunk=new String[count];
                    java.util.stream.IntStream.range(0,count).parallel().forEach(j->{
                        int i=first+j,from=From(i),to=(from+1)%USERS;
                        chunk[j]=nativeContract.getSignedTransactionForUserTransfer(Name(from),Name(to),BigInteger.ONE);
                        hashes[i]=Hash(chunk[j]);
                    });
                    for(int j=0;j<count;j++) {
                        int i=first+j;byte[] encoded=chunk[j].getBytes(StandardCharsets.US_ASCII);
                        offsets[i]=preparedBytes;spool.writeInt(encoded.length);spool.write(encoded);preparedBytes+=4+encoded.length;
                        manifest.write(JSON.toJson(Map.of("index",GlobalIndex(i),"hash",hashes[i])).replace("\n",""));manifest.newLine();
                    }
                }
            }
            final ByteBuffer[] prepared;
            try(FileChannel channel=FileChannel.open(preparedPath,StandardOpenOption.READ)) {
                prepared=MapPrepared(channel,offsets,preparedBytes);
            }
            result.put("prepared_file_bytes",preparedBytes);
            result.put("routing","ring: global_i=local_i*shards+shard,from=global_i%"+USERS+",to=(from+1)%"+USERS+",amount=1");
            result.put("sender_placement",SHARDS==1?"single controller":"one presigned sender per validator; shared logical accounts");
            result.put("prepare_s",(System.nanoTime()-prepareStart)/1e9);
            var decodedInspection=JsonParser.parseString(TransactionBuilderJniObj.decodeTransactionToJsonObj(ReadPrepared(prepared,offsets,0))).getAsJsonObject();
            Map<String,Object> signedInspection=new LinkedHashMap<>();
            for(String field:Arrays.asList("attribute","version","dataHash"))
                if(decodedInspection.has(field))signedInspection.put(field,decodedInspection.get(field));
            if(decodedInspection.has("data") && decodedInspection.get("data").isJsonObject()
                    && decodedInspection.getAsJsonObject("data").has("version"))
                signedInspection.put("data_version",decodedInspection.getAsJsonObject("data").get("version"));
            if(decodedInspection.has("data") && decodedInspection.get("data").isJsonObject())
                for(String field:Arrays.asList("to","blockLimit"))
                    if(decodedInspection.getAsJsonObject("data").has(field))
                        signedInspection.put(field,decodedInspection.getAsJsonObject("data").get(field));
            result.put("signed_transaction_inspection",signedInspection);
            if(fixedBlockLimit!=null) {
                var last=JsonParser.parseString(TransactionBuilderJniObj.decodeTransactionToJsonObj(ReadPrepared(prepared,offsets,total-1))).getAsJsonObject();
                BigInteger firstLimit=decodedInspection.getAsJsonObject("data").get("blockLimit").getAsBigInteger();
                BigInteger lastLimit=last.getAsJsonObject("data").get("blockLimit").getAsBigInteger();
                if(!fixedBlockLimit.equals(firstLimit)||!fixedBlockLimit.equals(lastLimit))throw new IllegalStateException("Signing horizon mismatch");
            }
            Files.writeString(output.resolveSibling("prepared.json"),JSON.toJson(Map.of(
                "requested",total,"prepared_bytes",preparedBytes,"prepare_s",result.get("prepare_s"),
                "block_limit_offset",limitOffset,"signed_transaction_inspection",signedInspection)));
            result.put("submitted_semantics","SDK submission attempts; not admission acknowledgements");
            BufferedWriter sentSamples=Files.newBufferedWriter(output.resolveSibling("sent-samples.jsonl"));
            long[] sent=new long[total], completed=new long[total]; byte[] outcomes=new byte[total];
            AtomicInteger next=new AtomicInteger(), submitted=new AtomicInteger(), success=new AtomicInteger(), failure=new AtomicInteger();
            Object statisticsLock=new Object();AtomicBoolean statisticsFrozen=new AtomicBoolean();
            CountDownLatch received=new CountDownLatch(total);
            AtomicLong lastCompletion=new AtomicLong();
            AtomicReferenceArray<TransactionCallback> callbacks=new AtomicReferenceArray<>(total);
            ConcurrentHashMap<String,AtomicInteger> errors=new ConcurrentHashMap<>();
            List<Map<String,Object>> samples=Collections.synchronizedList(new ArrayList<>());
            var initial=Snapshot(); result.put("before",initial);
            if(args.length>7) {
                Path gate=Paths.get(args[7]);
                // Observation-only plan: roughly two sampled transfers per sender per second.
                // Written before the start gate, so the controller can query all validators.
                List<Map<String,Object>> samplePlan=new ArrayList<>();
                int sampleEvery=Math.max(1,rate/SAMPLE_HZ);
                for(int i=0;i<total;i+=sampleEvery) {
                    double offsetMs=i*1000.0/rate;
                    if(offsetMs<warm*1000.0 || offsetMs>=(warm+seconds)*1000.0)continue;
                    Map<String,Object> sample=new LinkedHashMap<>();
                    sample.put("index",i);sample.put("hash",hashes[i]);sample.put("scheduled_offset_ms",offsetMs);
                    samplePlan.add(sample);
                }
                Files.writeString(Paths.get(args[7]+".samples.json"),JSON.toJson(samplePlan));
                Files.writeString(Paths.get(args[7]+".ready"),prefix);
                long waitUntil=System.currentTimeMillis()+180000;
                while(!Files.exists(gate)&&System.currentTimeMillis()<waitUntil)Thread.sleep(25);
                if(!Files.exists(gate))throw new IllegalStateException("Start gate timed out");
                long target=Long.parseLong(Files.readString(gate).trim());
                while(System.currentTimeMillis()<target)LockSupport.parkNanos(500000);
            }
            long start=System.nanoTime(); long epoch=System.currentTimeMillis();
            long sendDeadline=start+(warm+seconds)*1_000_000_000L;
            long observationDeadline=sendDeadline+5_000_000_000L;
            result.put("start_epoch_ms",epoch);
            System.out.println("START "+epoch);System.out.flush();
            ScheduledExecutorService monitor=Executors.newSingleThreadScheduledExecutor();
            if(!shortBudget) monitor.scheduleAtFixedRate(()->{
                try {
                    var row=Snapshot();row.put("elapsed_s",(System.nanoTime()-start)/1e9);
                    row.put("submitted",submitted.get());row.put("success",success.get());row.put("failed_callbacks",failure.get());samples.add(row);
                    if(samples.size()%10==0){System.out.println("PROGRESS submitted="+submitted+" success="+success+" failed="+failure);System.out.flush();}
                } catch(Exception e) { var row=new LinkedHashMap<String,Object>();row.put("error",e.toString());samples.add(row); }
            },0,1,TimeUnit.SECONDS);
            ExecutorService senders=Executors.newFixedThreadPool(4);
            for(int worker=0;worker<4;worker++) senders.submit(()->{
                for(int i;(i=next.getAndIncrement())<total;) {
                    if(Thread.currentThread().isInterrupted() || (shortBudget && System.nanoTime()>=sendDeadline))break;
                    int index=i; long due=start+(long)(i*1e9/rate);
                    long delay;while((delay=due-System.nanoTime())>0) {
                        if(Thread.currentThread().isInterrupted() || (shortBudget && System.nanoTime()>=sendDeadline))break;
                        LockSupport.parkNanos(Math.min(delay,1_000_000));
                    }
                    while(submitted.get()-success.get()-failure.get()>maxInflight) {
                        if(Thread.currentThread().isInterrupted() || (shortBudget && System.nanoTime()>=sendDeadline))break;
                        LockSupport.parkNanos(1_000_000);
                    }
                    if(Thread.currentThread().isInterrupted() || (shortBudget && System.nanoTime()>=sendDeadline))break;
                    synchronized(statisticsLock) {
                        long attemptTime=System.nanoTime();
                        if(statisticsFrozen.get() || (shortBudget && attemptTime>=sendDeadline))break;
                        sent[index]=attemptTime;submitted.incrementAndGet();
                        if(index>=rate*warm && index%Math.max(1,rate/SAMPLE_HZ)==0) {
                            try {
                                sentSamples.write(JSON.toJson(Map.of("index",index,"hash",hashes[index],"sent_offset_ns",attemptTime-start)).replace("\n",""));
                                sentSamples.newLine();sentSamples.flush();
                            } catch(IOException e) {throw new UncheckedIOException(e);}
                        }
                    }
                    TransactionCallback callback=new TransactionCallback(){
                        final AtomicBoolean done=new AtomicBoolean();
                        void Complete(boolean ok,String error){
                            synchronized(statisticsLock) {
                                long now=System.nanoTime();
                                if(statisticsFrozen.get() || (shortBudget && now>=observationDeadline))return;
                                if(!done.compareAndSet(false,true))return;
                                completed[index]=now;outcomes[index]=(byte)(ok?1:2);
                                lastCompletion.accumulateAndGet(now,Math::max);
                                if(ok) success.incrementAndGet();else {failure.incrementAndGet();errors.computeIfAbsent(error,k->new AtomicInteger()).incrementAndGet();}
                                callbacks.set(index,null);
                                received.countDown();
                            }
                        }
                        public void onResponse(TransactionReceipt r){
                            try {Complete(Success(r),"receipt:"+r.getStatus()+":"+r.getOutput());}
                            catch(Exception e){Complete(false,e.toString());}
                        }
                        public void onError(int code,String msg){Complete(false,"sdk:"+code+":"+msg);}
                        public void onTimeout(){Complete(false,"timeout");}
                    };
                    callback.setTimeout(120000);
                    callbacks.set(index,callback);
                    try {client.sendTransactionAsync(ReadPrepared(prepared,offsets,index),false,callback);}catch(Exception e){callback.onError(-1,e.toString());}

                }
            });
            senders.shutdown();
            boolean sendFinished=senders.awaitTermination(shortBudget?Math.max(0,sendDeadline-System.nanoTime()):TimeUnit.SECONDS.toNanos(warm+seconds+180),TimeUnit.NANOSECONDS);
            if(shortBudget && !sendFinished)senders.shutdownNow();
            long sendEnd=System.nanoTime();boolean drainFinished;
            if(shortBudget) {
                while(System.nanoTime()<observationDeadline && submitted.get()>success.get()+failure.get())
                    LockSupport.parkNanos(Math.min(1_000_000,observationDeadline-System.nanoTime()));
                drainFinished=submitted.get()==success.get()+failure.get();
            } else drainFinished=received.await(10,TimeUnit.SECONDS);
            AtomicInteger recovered=new AtomicInteger();
            AtomicInteger recoveredFailures=new AtomicInteger();
            if(!shortBudget && (!drainFinished || failure.get()>0)) {
                ExecutorService queries=Executors.newFixedThreadPool(8);
                long deadline=System.nanoTime()+60_000_000_000L;
                int queryCursor=0;
                while((received.getCount()>0||failure.get()>0)&&System.nanoTime()<deadline) {
                    List<Future<?>> pendingQueries=new ArrayList<>();
                    for(int scanned=0;scanned<total&&pendingQueries.size()<1000;scanned++) {
                        int i=queryCursor;queryCursor=(queryCursor+1)%total;
                        TransactionCallback cb=callbacks.get(i);if(outcomes[i]==1||sent[i]==0)continue;
                        int index=i;
                        pendingQueries.add(queries.submit(()->{
                            try {
                                var r=client.getTransactionReceipt(hashes[index],false).getTransactionReceipt();
                                if(r!=null&&hashes[index].equalsIgnoreCase(r.getTransactionHash())&&Success(r)){
                                    recovered.incrementAndGet();
                                    if(outcomes[index]==2){
                                        long now=System.nanoTime();completed[index]=now;outcomes[index]=1;
                                        failure.decrementAndGet();success.incrementAndGet();recoveredFailures.incrementAndGet();
                                        lastCompletion.accumulateAndGet(now,Math::max);
                                    }else if(cb!=null)cb.onResponse(r);
                                }
                            }catch(Exception ignored){}
                        }));
                    }
                    for(var f:pendingQueries) {
                        long remaining=deadline-System.nanoTime();
                        if(remaining<=0)break;
                        try{f.get(remaining,TimeUnit.NANOSECONDS);}
                        catch(TimeoutException e){break;}
                    }
                    if(received.getCount()>0||failure.get()>0)Thread.sleep(1000);
                }
                queries.shutdownNow();queries.awaitTermination(5,TimeUnit.SECONDS);
                drainFinished=received.getCount()==0;
            }
            synchronized(statisticsLock) { statisticsFrozen.set(true); }
            sentSamples.close();
            result.put("queried_receipts",recovered.get());
            result.put("recovered_callback_failures",recoveredFailures.get());
            monitor.shutdownNow();if(!shortBudget)monitor.awaitTermination(10,TimeUnit.SECONDS);
            result.put("send_finished",sendFinished);result.put("drain_finished",drainFinished);
            result.put("send_s",(sendEnd-start)/1e9);result.put("drain_s",Math.max(0,(lastCompletion.get()-sendEnd)/1e9));
            result.put("submitted",submitted.get());result.put("success",success.get());result.put("failures",failure.get());
            result.put("unresolved",Math.max(0,submitted.get()-success.get()-failure.get()));
            result.put("unsubmitted",total-submitted.get());result.put("errors",errors);result.put("samples",samples);
            long windowStart=start+warm*1_000_000_000L,windowEnd=windowStart+seconds*1_000_000_000L;
            int sentInWindow=0,confirmedInWindow=0,backlogStart=0,backlogEnd=0;long[] lat=new long[total];int n=0;
            long[] expected=new long[USERS];Arrays.fill(expected,INITIAL.longValueExact());
            for(int i=0;i<total;i++) {
                if(sent[i]>=windowStart&&sent[i]<windowEnd){sentInWindow++;if(outcomes[i]==1)lat[n++]=completed[i]-sent[i];}
                if(outcomes[i]==1){expected[From(i)]--;expected[(From(i)+1)%USERS]++;if(completed[i]>=windowStart&&completed[i]<windowEnd)confirmedInWindow++;}
                if(sent[i]>0&&sent[i]<windowStart&&(completed[i]==0||completed[i]>=windowStart))backlogStart++;
                if(sent[i]>0&&sent[i]<windowEnd&&(completed[i]==0||completed[i]>=windowEnd))backlogEnd++;
            }
            lat=Arrays.copyOf(lat,n);Arrays.sort(lat);
            result.put("actual_send_tps",sentInWindow/(double)seconds);
            result.put("receipt_tps",confirmedInWindow/(double)seconds);
            result.put("overall_tps",success.get()/((lastCompletion.get()-start)/1e9));
            result.put("p50_ms",lat.length==0?null:Percentile(lat,.5));result.put("p95_ms",lat.length==0?null:Percentile(lat,.95));result.put("p99_ms",lat.length==0?null:Percentile(lat,.99));
            result.put("latency_success_samples",lat.length);result.put("latency_includes_only_success",true);
            long[] scheduledLat=new long[n];int scheduledCount=0;
            for(int i=0;i<total;i++)if(sent[i]>=windowStart&&sent[i]<windowEnd&&outcomes[i]==1)
                scheduledLat[scheduledCount++]=completed[i]-(start+(long)(i*1e9/rate));
            Arrays.sort(scheduledLat);result.put("scheduled_p99_ms",scheduledLat.length==0?null:Percentile(scheduledLat,.99));
            Map<Long,Integer> histogram=new TreeMap<>();
            for(long value:lat)histogram.merge((value+999999)/1000000,1,Integer::sum);
            result.put("latency_histogram_ms",histogram);
            Map<Long,Integer> scheduledHistogram=new TreeMap<>();
            for(long value:scheduledLat)scheduledHistogram.merge((value+999999)/1000000,1,Integer::sum);
            result.put("scheduled_latency_histogram_ms",scheduledHistogram);
            List<Map<String,Object>> sampledTransactions=new ArrayList<>();
            int sampleEvery=Math.max(1,rate/SAMPLE_HZ);
            for(int i=0;i<total;i+=sampleEvery) {
                double offsetMs=i*1000.0/rate;
                if(offsetMs<warm*1000.0 || offsetMs>=(warm+seconds)*1000.0)continue;
                Map<String,Object> sample=new LinkedHashMap<>();
                sample.put("index",i);sample.put("hash",hashes[i]);sample.put("scheduled_offset_ms",offsetMs);
                sample.put("sent_offset_ms",sent[i]>0?(sent[i]-start)/1e6:null);
                sample.put("receipt_offset_ms",completed[i]>0?(completed[i]-start)/1e6:null);
                sample.put("success",outcomes[i]==1);sampledTransactions.add(sample);
            }
            result.put("sampled_transactions",sampledTransactions);
            result.put("backlog_start",backlogStart);result.put("backlog_end",backlogEnd);
            result.put("backlog_growth_per_s",(backlogEnd-backlogStart)/(double)seconds);
            Files.write(output.resolveSibling("outcomes.bin"),outcomes);
            try(DataOutputStream out=new DataOutputStream(new BufferedOutputStream(Files.newOutputStream(output.resolveSibling("sent-offset-ns.bin"))))) {
                for(long value:sent)out.writeLong(value==0?-1:value-start);
            }
            // Save measured data before post-run verification so failed runs remain inspectable.
            Files.writeString(output,JSON.toJson(result));
            if(shortBudget) {
                result.put("balances_checked",0);result.put("balance_verification","not_performed_short_budget");
                result.put("balance_mismatches",null);result.put("observation_budget_seconds",5);
                Files.writeString(output,JSON.toJson(result));
                System.out.println("SHORT_RESULT "+output+" submitted="+submitted+" success="+success+" unresolved="+result.get("unresolved"));
                return;
            }
            Thread.sleep(1500); result.put("after",Snapshot());
            AtomicInteger mismatches=new AtomicInteger();
            ExecutorService checks=Executors.newFixedThreadPool(8);
            for(int i=0;i<USERS;i++){int index=i;checks.submit(()->{
                try {
                    BigInteger balance;
                    if(nativeMode){var value=nativeContract.userBalance(Name(index));if(value.getValue1().signum()!=0)throw new IllegalStateException("balance status");balance=value.getValue2();}
                    else balance=contract.balanceOf(Name(index));
                    if(!balance.equals(BigInteger.valueOf(expected[index])))mismatches.incrementAndGet();
                }catch(Exception e){mismatches.incrementAndGet();}
            });}
            checks.shutdown();boolean checked=checks.awaitTermination(120,TimeUnit.SECONDS);
            result.put("balance_mismatches",mismatches.get());result.put("balances_checked",checked?USERS:0);
            result.put("expected_balances",expected);
            Files.writeString(output,JSON.toJson(result));
            System.out.println("RESULT "+output+" TPS="+result.get("receipt_tps")+" P99="+result.get("p99_ms")+" failures="+failure+" balances="+mismatches);
        } finally { sdk.stopAll(); }
    }
}
