# 公共类群与八轮 Work 聚合证明

实现入口为 `Crypto/WorkBatchVdf.h`，命名空间为 `chain::work_batch_vdf`，算法版本为 1。`Engine` 提供输出计算、单份证明和八轮聚合证明；实现位于 `Crypto/VDF.cpp`。当前用于独立测试，节点仍使用原有 Work 算法、创世参数和票编码。运行方法及计时字段见 [WorkBatchVdfBenchmark.md](../Test/WorkBatchVdfBenchmark.md)。

公共判别式由链标识和算法版本确定：

\[
D=\operatorname{CreateDiscriminant}
  \bigl(H(\text{domain}_{G}\parallel\operatorname{LE64}(v)
  \parallel\text{chainID}),1024\bigr),\qquad G=\mathrm{Cl}(D).
\]

`CreateDiscriminant` 生成负素数判别式，满足 \(D\equiv1\pmod8\)。同一条链上的身份和轮次共用 \(G\)，无需秘密参数。每个 `Engine` 构造时生成一次 \(D\)；`Context` 保存链标识、公钥和迭代次数 \(T\)。

每轮输入和输出为：

\[
x_i=\operatorname{HashToClassGroup}
  (v,D,\text{chainID},pk,T,i,\text{anchor}_i,y_{i-1}),
\qquad y_i=x_i^{2^T}.
\]

`anchor` 是调用方给出的该轮区块摘要。第 0 轮以 100 字节全零值表示没有前驱；以后各轮使用前一轮的实际输出。所有整数使用固定长度编码，轮次、版本和 \(T\) 使用 64 位小端编码。类群元素使用规范化的 100 字节编码。

`HashToClassGroup` 使用 Wesolowski 的单大素数形式映射：令 \(A=\lfloor\sqrt{|D|}/2\rfloor\)，通过 SHA-256 展开、截位和拒绝采样均匀选取奇数 \(3\le a<A\)，直到 \(a\) 为素数且 \(\left(\frac Da\right)=1\)。用 Tonelli–Shanks 求平方根，选择奇数根并用独立哈希位确定符号，构造：

\[
b^2\equiv D\pmod a,\qquad
x_i=\left[a,b,\frac{b^2-D}{4a}\right].
\]

映射均匀采样满足条件的大素数形式子集。采样哈希绑定完整输入和 \(D\)，元素没有公开的小固定基分解。算法依据 [How (not) to hash into class groups of imaginary quadratic fields?，§4.2 / Figure 5](https://eprint.iacr.org/2024/034) 和 [An Efficient Hash Function for Imaginary Class Groups，§4.1 / Lemma 1](https://eprint.iacr.org/2024/295) 中描述的原始单素数构造。

固定分组从轮次 0 开始。第 \(g\) 组包含：

\[
G_g=\{8g,8g+1,\ldots,8g+7\},\qquad
N(n)=\left\lfloor\frac n8\right\rfloor.
\]

\(n\) 是已经完成输出计算的轮数。每完成一轮先保存输出；仅当 \(n>0\) 且 \(n\bmod8=0\) 时，为第 \(n/8-1\) 组生成证明。对应接口为 `GroupCount(n)`、`GroupFirstRound(g)` 和 `IsGroupComplete(n)`，最后一个函数在 8、16、24 等计数处返回真。

`Engine::ProveGroup(g, records)` 要求八条记录的首轮为 \(8g\)，且内部轮次和前驱输出连续；长度不足八条、非对齐起点和错误组号都会被拒绝。`VerifyGroup` 也接收期望组号并检查同一条件。底层 `BatchProve` / `BatchVerify` 继续支持任意连续八轮，供旧滑动窗口实验复现；两种入口使用相同的数学证明格式。

抽样调用 `SampleGroups(context, seed, n, 4)`。它在 \(0,\ldots,N(n)-1\) 中均匀、不放回选取 \(\min(4,N(n))\) 个组号，按升序返回；不足八轮时返回空集合。未完成的尾部不参加抽样。实现使用独立哈希域，绑定版本、链标识、公钥、\(T\)、随机种子、轮数和请求数量；64 位拒绝采样消除取模偏差，Floyd 算法避免重复。验证者使用当前可抽样的历史轮数和同一随机种子计算期望组号。

对从轮次 \(s=8g\) 开始的完整一组，构造记录 \(M\)：算法域、版本、\(D\)、链标识、公钥、\(T\)、起始轮次、数量，以及按顺序排列的每轮输入、\(x_i\) 和 \(y_i\)。令：

\[
r_j=\operatorname{OS2IP}\!\left(
H(\text{domain}_{r}\parallel H(M)\parallel\operatorname{LE64}(j))[0:16]
\right),\qquad j=0,\ldots,7,
\]
\[
X=\prod_{j=0}^{7}x_{s+j}^{r_j},\qquad
Y=\prod_{j=0}^{7}y_{s+j}^{r_j}.
\]

系数为 128 位无符号整数。原型采用 Random Exponents 聚合方法，参见 [Practical Batch Proofs of Exponentiation，Figure 3b](https://cic.iacr.org/p/2/3/9/pdf)。随后对 \(Y=X^{2^T}\) 生成一份新的 Wesolowski 证明：

\[
\ell=\operatorname{HashPrime}
  \bigl(H(\text{domain}_{\ell}\parallel M\parallel\operatorname{enc}(X)
  \parallel\operatorname{enc}(Y)),264\bigr),
\]
\[
q=\left\lfloor\frac{2^T}{\ell}\right\rfloor,\qquad
\pi=X^q,\qquad u=2^T\bmod\ell,
\]
\[
\boxed{\pi^{\ell}X^u=Y.}
\]

计算 \(X\) 和 \(Y\) 时，分别将八个底数分成两组，每组预先计算 16 个子集乘积，再同时扫描八个系数的 128 位。每个有效位只平方一次，并从两张表各取至多一个乘积，结果与八次独立求幂相同。测试函数 testing::CheckMultiExponentiation 对零系数、最高位、前导零、单位元和混合系数使用独立求幂结果进行比较。

验证者重新构造八个输入、系数、\(X\)、\(Y\) 和 \(\ell\)，再检查该等式。Fiat–Shamir 的两个挑战使用不同域，绑定完整有序记录。记录不包含未来选举随机数，因此第 \(s+7\) 轮计算完成后就能生成该窗口证明。新证明的生成仍包含与 \(T\) 有关的指数运算；计时分别记录输出计算、映射、聚合、证明生成和验证。

每轮可以保存 \((y_i,\text{anchor}_i)\)，每完成八轮另存该组的一份 \(\pi\)。轮次可由文件索引确定，前驱输出从上一条记录读取。100 轮生成 12 份证明，最后四轮保留输出，等第 13 组完成后再生成证明。按当前字段长度计算，100 份输出与摘要加 12 份证明为：

\[
100(100+32)+12\times100=14400\text{ 字节}.
\]

上式未计文件头和索引。四个组包含 32 轮，证明部分共 400 字节；验证还需要 32 份输出及每组首个前驱输出，区块摘要可从账本读取。历史不足四个完整组时抽取全部完整组。原滑动窗口模式在 100 轮时产生 93 份证明，对应输出、摘要和证明共 22500 字节，保留作对照。

`VerifyGroup` 检查组号与首轮对应，再由 `BatchVerify` 检查八轮的连续性、前驱输出相接、元素规范编码和聚合证明。调用方还要将链标识、公钥、\(T\)、每轮摘要与所请求的历史记录比较，检查提交组号与抽样结果一致且没有重复，并按共识规则检查每组首个前驱输出。整个历史的连续性需要调用方提供相应的前驱记录；这项数据检查也应计入实际验票耗时。接口允许多个线程共享一个 `Engine`，每次调用使用独立的 `Timings`。本轮未增加证明验证缓存。

随机指数聚合依赖类群中的低阶元素困难假设（low-order assumption）和 Fiat–Shamir 的随机预言机模型；Wesolowski 证明依赖未知阶类群中的自适应求根困难假设（adaptive root assumption）。后者与强 RSA 假设相关，但安全分析应使用它的具体定义。参见 [Efficient verifiable delay functions](https://eprint.iacr.org/2018/623)。输出需要顺序计算还依赖重复平方的顺序性假设；将多个身份的输出解释为相应倍数的累计工作量，需要进一步分析并行重复平方假设，参见 [Practical Batch Proofs of Exponentiation，§2、§6](https://cic.iacr.org/p/2/3/9/pdf)。

当前 1024 位判别式和 100 字节元素沿用旧实现的参数，供同参数性能比较。整套方案的安全位数取决于类群参数和上述假设，128 位聚合系数本身不确定整套方案的安全位数。

接入节点时需要确定新的共识版本和类群参数，定义含固定组号、输出和聚合证明的票编码，更新 Work 文件格式、历史输入检查和同步恢复，并将每八轮生成证明的调度与已有验证线程接通。公共判别式应按链复用，让不同身份共享同一个 \(D\)，避免每次收到新候选就临时构造 `Engine` 并重新生成判别式；当前原型的构造时间在基准中单独记录。随后用相同节点数和交易负载比较验票耗时、TPS、确认时间与重组次数。
