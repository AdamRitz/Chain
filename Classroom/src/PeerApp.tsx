import React, { useEffect, useRef, useState } from "react";
import { version } from "../package.json";
import {
  Activity,
  ArrowRight,
  ArrowUpRight,
  Box,
  CheckCircle2,
  ChevronRight,
  Copy,
  Download,
  Globe2,
  Hash,
  Layers3,
  LoaderCircle,
  LogOut,
  MessageCircle,
  Network,
  Play,
  Plus,
  Send,
  Square,
  Users,
  Wallet,
  X,
} from "lucide-react";
import { api, apiView, bytes, download, number, short, type Row } from "./api";
import { BlockTransaction, CanSend, ChainDrafts, ChainLabel, FundingPending, FundingText, MergeMessages, SelectedMessage, StaleViewError, type ChainDraft } from "./model";
import { WalletActions, WalletIdentityChanged } from "./wallet";
import { WalletPanel } from "./WalletPanel";
import { NetworkPanel } from "./NetworkPanel";
import { WorkComputeSettings } from "./WorkComputeSettings";
import { InviteInput, InviteShare } from "./InviteDialogs";
import { CanJoinPreview, ConnectionText, JoinText } from "./invite";
import { BlockTable, Metric, Outbox, PanelTitle, Topology } from "./components";
import "./style.css";

const views = [
  {
    id: "chat",
    title: "聊天室",
    icon: MessageCircle,
  },
  {
    id: "wallet",
    title: "我的账户",
    icon: Wallet,
  },
  {
    id: "blocks",
    title: "链上记录",
    icon: Layers3,
  },
  {
    id: "network",
    title: "节点与连接",
    icon: Network,
  },
  {
    id: "home",
    title: "链状态",
    icon: Activity,
  },
] as const;
function TxText(tx: Row) {
  if ((tx.receipt?.status ?? tx.execution_status ?? 0) !== 0)
    return "合约执行失败";
  return tx.state === "included"
    ? "已上链"
    : tx.state === "reorganized"
      ? "退出主链，等待重新入块"
      : "等待入块";
}

type Request = (name: string, values?: Row, label?: string) => Promise<any>;

function useChainField<Key extends keyof ChainDraft>(drafts: ChainDrafts, id: string, key: Key) {
  const [value, setValue] = useState<ChainDraft[Key]>(() => drafts.Read(id)[key]);
  const update = (next: React.SetStateAction<ChainDraft[Key]>) => {
    const current = drafts.Read(id)[key];
    const resolved = typeof next === "function" ? next(current) : next;
    drafts.Write(id, { [key]: resolved } as Partial<ChainDraft>);
    setValue(resolved);
  };
  return [value, update] as const;
}

export function PeerApp() {
  const [state, setState] = useState<Row>({});
  const [revision, setRevision] = useState(0);
  const [transition, setTransition] = useState("");
  const [error, setError] = useState("");
  const [modal, setModal] = useState("");
  const [drafts] = useState(() => new ChainDrafts());
  const polling = useRef(false);
  const moving = useRef(false);
  const walletView = useRef<Row>({});
  const accept = (value: Row, remount = false) => {
    const previous = apiView.Capture();
    const walletChanged = value.wallet_session !== undefined && previous.walletSession !== value.wallet_session;
    apiView.Select(value.network?.id || "", value.wallet_session);
    if (WalletIdentityChanged(walletView.current, value)) drafts.ClearWallet();
    walletView.current = value;
    if (remount || walletChanged) { apiView.Invalidate(); setRevision(old => old + 1); }
    setState(value);
  };
  const refresh = async () => {
    if (polling.current || moving.current) return;
    polling.current = true;
    const scope = apiView.Capture();
    try {
      const value = await api("status");
      if (apiView.Current(scope)) accept(value);
    } catch (failure) {
      if (apiView.Current(scope) && !(failure instanceof StaleViewError)) {
        setError((failure as Error).message);
        setState(old => ({ ...old, running: false, contract_ready: false, connection_error: true }));
      }
    } finally { polling.current = false; }
  };
  const request: Request = async (name, values = {}, label = "正在处理") => {
    if (moving.current) throw Error("正在切换链或钱包，请稍候。");
    const changesChain = ["create", "join", "network_switch"].includes(name);
    const changesWallet = WalletActions.has(name);
    const changesView = changesChain || changesWallet;
    if (changesView) {
      moving.current = true;
      apiView.Invalidate();
      setTransition(label);
      setError("");
    }
    const scope = apiView.Capture();
    const submittedInvite = drafts.Read(scope.networkId).invite;
    try {
      const result = await api(name, values);
      if (!apiView.Current(scope)) throw new StaleViewError();
      if (name === "join" && drafts.Read(scope.networkId).invite === submittedInvite)
        drafts.Write(scope.networkId, { invite: "" });
      if (["create", "join"].includes(name) && result.network?.id)
        drafts.Write(result.network.id, { view: "chat" });
      if (changesChain) setModal("");
      if (changesWallet) {
        if (["lock", "logout", "wallet_select"].includes(name)) setModal("wallets");
        else if (result.unlocked) setModal(value => ["wallet", "wallets"].includes(value) ? "" : value);
      }
      if (result.has_wallet !== undefined) accept(result, changesView);
      else await refresh();
      if (!changesView && !apiView.Current(scope)) throw new StaleViewError();
      return result;
    } catch (failure) {
      if (changesView) {
        // A timed-out request may already have switched the backend. Read its
        // authoritative selection before enabling any further chain action.
        apiView.Invalidate();
        try { accept(await api("status"), true); }
        catch {
          setState(old => ({ ...old, running: false, contract_ready: false, connection_error: true }));
          setRevision(old => old + 1);
        }
      }
      if (!(failure instanceof StaleViewError)) setError((failure as Error).message);
      throw failure;
    } finally {
      if (changesView) { moving.current = false; setTransition(""); void refresh(); }
    }
  };
  useEffect(() => {
    void refresh();
    const timer = setInterval(refresh, 1200);
    window.addEventListener("norn-invite-ready", refresh);
    return () => { clearInterval(timer); window.removeEventListener("norn-invite-ready", refresh); apiView.Invalidate(); };
  }, []);
  const switchNetwork = (id: string) => {
    if (!id || id === state.network?.id || moving.current) return;
    const target = (state.networks || []).find((entry: Row) => entry.id === id);
    if (!target) return;
    void request("network_switch", { id }, `正在切换到「${target.title}」`)
      .catch(failure => { if (!(failure instanceof StaleViewError)) setError(failure.message); });
  };
  return <ChainView key={`${state.network?.id || ""}:${revision}`} s={state} request={request} drafts={drafts}
    transition={transition} externalError={error} clearExternalError={() => setError("")} switchNetwork={switchNetwork} modal={modal} setModal={setModal} />;
}

function ChainView({ s, request, drafts, transition, externalError, clearExternalError, switchNetwork, modal, setModal }: {
  s: Row; request: Request; drafts: ChainDrafts; transition: string; externalError: string;
  clearExternalError: () => void; switchNetwork: (id: string) => void;
  modal: string; setModal: React.Dispatch<React.SetStateAction<string>>;
}) {
  const chainId = s.network?.id || "";
  const viewScope = useRef(apiView.Capture());
  const [view, setView] = useChainField(drafts, chainId, "view");
  const [localBusy, setBusy] = useState("");
  const busy = transition || localBusy;
  const [error, setError] = useState("");
  const [notice, setNotice] = useState("");
  const [password, setPassword] = useState("");
  const [title, setTitle] = useChainField(drafts, chainId, "title");
  const [workIterations, setWorkIterations] = useState(3000000);
  const [workGroups, setWorkGroups] = useState(4);
  const [workGroupSize, setWorkGroupSize] = useState(16);
  const validWorkParameters = Number.isInteger(workIterations) && workIterations >= 4096 && workIterations <= 100000000 &&
    Number.isInteger(workGroups) && workGroups >= 1 && workGroups <= 32 &&
    Number.isInteger(workGroupSize) && workGroupSize >= 1 && workGroupSize <= 64 && workGroups * workGroupSize <= 256;
  const [nickname, setNickname] = useChainField(drafts, chainId, "nickname");
  const [invite, setInvite] = useChainField(drafts, chainId, "invite");
  const [joinPreview, setJoinPreview] = useState<Row | null>(null);
  const incomingSeen = useRef("");
  const [room, setRoom] = useChainField(drafts, chainId, "room");
  const [body, setBody] = useChainField(drafts, chainId, "body");
  const [roomName, setRoomName] = useChainField(drafts, chainId, "roomName");
  const [receiver, setReceiver] = useChainField(drafts, chainId, "receiver");
  const [amount, setAmount] = useChainField(drafts, chainId, "amount");
  const [selected, setSelected] = useState<Row | null>(null);
  const [block, setBlock] = useState<Row | null>(null);
  const [height, setHeight] = useChainField(drafts, chainId, "height");
  const [history, setHistory] = useState<Row[]>([]);
  const [offset, setOffset] = useState(50);
  const actionTicket = useRef(0);
  const chatEnd = useRef<HTMLDivElement>(null);
  useEffect(() => {
    if (!notice) return;
    const timer = setTimeout(() => setNotice(""), 4500);
    return () => clearTimeout(timer);
  }, [notice]);
  useEffect(() => {
    setHistory([]);
    setOffset(50);
    setBlock(null);
    setSelected(null);
    setModal(value => ["message", "transaction"].includes(value) ? "" : value);
  }, [s.reorg_count]);
  const action = async (name: string, values: Row = {}, label = "正在处理") => {
    if (!apiView.Current(viewScope.current)) throw new StaleViewError();
    const ticket = ++actionTicket.current;
    setBusy(label);
    setError("");
    clearExternalError();
    try {
      const result = await request(name, values, label);
      if (!["create", "join", "network_switch"].includes(name) && !WalletActions.has(name) && !apiView.Current(viewScope.current))
        throw new StaleViewError();
      return result;
    } catch (failure) {
      if (ticket === actionTicket.current && !(failure instanceof StaleViewError)) setError((failure as Error).message);
      throw failure;
    } finally {
      if (ticket === actionTicket.current) setBusy("");
    }
  };
  const run = (name: string, values: Row = {}, label?: string) =>
    void action(name, values, label).catch(() => {});
  const copy = (text: string) =>
    void navigator.clipboard
      .writeText(text)
      .then(() => setNotice("已复制"))
      .catch(() => setError("复制失败，请手动选择文字复制。"));
  const network = s.network;
  const networks: Row[] = s.networks?.length ? s.networks : network ? [network] : [];
  const wallet = (s.wallets || []).find(
    (item: Row) => item.id === s.active_wallet,
  );
  const balance = wallet?.balance || "0";
  const nodes: Row[] = s.nodes || [];
  const peers = nodes.reduce(
    (total, node) => total + (node.connections || []).length,
    0,
  );
  const rooms: Row[] = s.rooms || [];
  const currentRoom = rooms.find((item) => item.id === room);
  const messages = MergeMessages(history, s.messages || []).filter(
    (item) => item.room === room,
  );
  const pending = (s.outbox || []).filter(
    (item: Row) =>
      item.body &&
      item.room === room &&
      !messages.some((message) => message.tx_hash === item.hash),
  );
  const inspected = SelectedMessage(selected, messages);
  const transaction = (s.outbox || []).find((item: Row) => item.hash === selected?.hash) || selected;
  const fundingText = FundingText(s);
  const fundingPending = FundingPending(s);
  const fundingFailed = ["error", "unavailable"].includes(s.funding_state?.phase);
  const canSend = CanSend(body, {
    unlocked: !!s.unlocked,
    running: !!s.running && (!s.connection_state || s.connection_state.phase === "ready"),
    contractReady: !!s.contract_ready,
    roomOpen: !!currentRoom?.open,
    busy: !!busy,
    fundingReady: !fundingPending,
  });
  const openJoin = () => {
    setInvite(current => JoinText(current, s));
    setJoinPreview(null);
    setError("");
    setModal("join");
  };
  const enter = async (joining: boolean) => {
    const submittedInvite = invite;
    let scope = apiView.Capture();
    try {
      if (joining && !CanJoinPreview(joinPreview, joinPreview?.id || "")) throw Error("正在连接节点并获取链配置，请稍候。");
      if (!joining && !validWorkParameters) throw Error("请检查 Work 参数，抽查总数最多 256 个周期。");
      if (!s.unlocked)
        await request(
          s.has_wallet ? "unlock" : "wallet_create",
          { password },
          "正在打开本机账户",
        );
      scope = apiView.Capture();
      if (nickname.trim())
        await request("nickname", { nickname: nickname.trim() });
      if (!apiView.Current(scope)) throw new StaleViewError();
      if (joining && drafts.Read(chainId).invite !== submittedInvite)
        throw Error("加入地址已更改，请重新检查后连接。");
      await request(
        joining ? "join" : "create",
        joining ? { preview_id: joinPreview!.id } : { title, work_iterations: workIterations, work_groups: workGroups, work_group_size: workGroupSize },
        joining ? "正在加入链" : "正在创建链",
      );
      setModal("");
      setPassword("");
      setNotice(
        joining
          ? "正在连接"
          : "创建成功",
      );
    } catch (failure) {
      if (!(failure instanceof StaleViewError)) setError((failure as Error).message);
    }
  };
  const send = async (text = body, target = room) => {
    try {
      await action("message", { room: target, body: text }, "正在签名发送");
      setBody(drafts.Sent(chainId, text));
      setNotice("消息已提交");
    } catch {}
  };
  const openBlock = async (at: number, start = 0) => {
    try {
      setBlock(
        await action(
          "block",
          { height: at, offset: start, limit: 10,
            ...(start > 0 && block?.height === at ? { expected_hash: block.hash } : {}) },
          "正在读取区块",
        ),
      );
      setView("blocks");
    } catch {}
  };
  useEffect(() => {
    chatEnd.current?.scrollIntoView({ block: "nearest" });
  }, [view, messages.at(-1)?.id, pending.length]);
  useEffect(() => {
    const value = s.incoming_invitation;
    if (!value?.id || value.id === incomingSeen.current || busy || (modal && modal !== "join")) return;
    incomingSeen.current = value.id;
    setInvite(value.text || ""); setJoinPreview(null); setModal("join");
    if (value.error) setError(value.error);
    void api("invite_received", { id: value.id }).catch(() => {});
  }, [s.incoming_invitation?.id, busy, modal]);
  const currentView = views.find((item) => item.id === view)!;
  return (
    <div className="shell">
      <aside className="sidebar">
        <div className="brand">
          <span className="brand-mark">
            <Layers3 size={25} />
          </span>
          <div>
            NornV2<span>学术聊天室</span>
          </div>
        </div>
        <nav>
          {views.map((item) => (
            <button
              key={item.id}
              className={view === item.id ? "nav active" : "nav"}
              aria-label={item.title}
              title={item.title}
              onClick={() => setView(item.id)}
            >
              <item.icon size={19} />
              <span>{item.title}</span>
            </button>
          ))}
        </nav>
        <div className="sidebar-foot">
          <span className="tiny-dot" />
          NornV2 {version}
        </div>
      </aside>
      <main>
        <header>
          <div className="breadcrumb">
            NornV2 <ChevronRight size={14} />
            <span>{currentView.title}</span>
          </div>
          <div className="header-right">
            <button className="button secondary compact" aria-label="创建链" disabled={!!busy || s.has_wallet === undefined} onClick={() => { setError(""); setModal("create"); }}><Plus size={15} />创建链</button>
            <button className="button secondary compact" aria-label="加入链" disabled={!!busy || s.has_wallet === undefined} onClick={openJoin}><Globe2 size={15} />加入链</button>
            {network && <button className="button primary compact" disabled={!!busy} onClick={() => setModal("share")}><Users size={15} />邀请朋友</button>}
            <span className={"connection " + (s.running ? "connected" : "")} aria-label="链同步状态" role="status">
              <i />
              {s.connection_error
                ? "本机服务连接中断"
                : s.running
                  ? ConnectionText(s)
                  : "节点未运行"}
            </span>
            <button
              className="avatar"
              title="钱包与登录"
              aria-label="钱包与登录"
              onClick={() => setModal("wallets")}
            >
              <Wallet size={18} />
            </button>
          </div>
        </header>
        <div className="content">
          {!!networks.length && <section className="chain-switcher" aria-label="链选择与指纹">
            <label className="field">当前链
              <select aria-label="选择链" value={network?.id || ""} disabled={!!busy} onChange={event => switchNetwork(event.target.value)}>
                {!network && <option value="">选择已保存的链</option>}
                {networks.map(entry => <option key={entry.id} value={entry.id}>{ChainLabel(entry)} · {entry.running ? "运行中" : "已停止"}</option>)}
              </select>
            </label>
            {network && <label className="field chain-fingerprint">链指纹
              <span><code className="mono" aria-label="当前链指纹" title={network.genesis_root || ""}>{short(network.genesis_root || "", 10)}</code>
                <button className="icon-button" aria-label="复制链指纹" title="复制完整链指纹" disabled={!network.genesis_root} onClick={() => copy(network.genesis_root)}><Copy size={16} /></button>
              </span>
            </label>}
          </section>}
          <div className="page-title">
            <div>
              <h1>{currentView.title}</h1>
            </div>
            {network && view === "network" && (
              <div className="page-actions">
                <button
                  className="button secondary"
                  disabled={!!busy}
                  onClick={() => run(s.running ? "stop" : "start")}
                >
                  {s.running ? <Square size={15} /> : <Play size={15} />}
                  {s.running ? "停止节点" : "恢复节点"}
                </button>
                <button
                  className="button secondary"
                  disabled={!!busy}
                  onClick={openJoin}
                >
                  <Globe2 size={16} />
                  加入聊天室
                </button>
              </div>
            )}
          </div>
          {(error || externalError) && !modal && (
            <div className="alert error" role="alert">
              <span>{error || externalError}</span>
              <button aria-label="关闭错误" onClick={() => { setError(""); clearExternalError(); }}>
                <X size={16} />
              </button>
            </div>
          )}
          {s.last_error && (
            <div className="alert warning">连接提示：{s.last_error}</div>
          )}
          {!network && (
            <section className="welcome">
              <div className="welcome-illustration">
                <div className="orb a">
                  <MessageCircle />
                </div>
              </div>
              <span className="pill teal">NornV2</span>
              <h2>加入或创建聊天室</h2>
              <div className="welcome-options peer-options">
                <button onClick={() => setModal("create")}>
                  <span className="option-icon">
                    <Globe2 />
                  </span>
                  <b>创建聊天室 <ArrowRight size={17} /></b>
                </button>
                <button onClick={openJoin}>
                  <span className="option-icon blue">
                    <Users />
                  </span>
                  <b>加入聊天室 <ArrowRight size={17} /></b>
                </button>
              </div>
            </section>
          )}
          {network && view === "chat" && (
            <div className="chat-layout peer-chat-layout">
              <aside className="room-panel">
                <div className="room-heading">
                  <h3>讨论分组</h3>
                  <span className="pill">{rooms.length}</span>
                </div>
                {rooms.map((item) => (
                  <button
                    className={room === item.id ? "room active" : "room"}
                    key={item.id}
                    onClick={() => {
                      setRoom(item.id);
                      setSelected(null);
                    }}
                  >
                    <Hash size={16} />
                    <span>{item.name}</span>
                  </button>
                ))}
                {network.chat_version >= 2 && (
                  <div className="peer-room-create">
                    <input
                      aria-label="讨论分组名称"
                      value={roomName}
                      onChange={(event) => setRoomName(event.target.value)}
                      placeholder="讨论分组名称"
                    />
                    <button
                      className="button secondary full"
                      disabled={
                        !s.unlocked ||
                        !s.running ||
                        fundingPending ||
                        !!busy ||
                        !roomName.trim() ||
                        bytes(roomName) > 96
                      }
                      onClick={async () => {
                        try {
                          await action("room", { name: roomName.trim() });
                          setRoomName("");
                        } catch {}
                      }}
                    >
                      <Plus size={15} />
                      创建分组
                    </button>
                  </div>
                )}
              </aside>
              <section className="chat-main">
                <div className="chat-top">
                  <div>
                    <h3>
                      <Hash size={19} />
                      {currentRoom?.name || "正在同步讨论分组"}
                    </h3>
                  </div>
                  <button
                    className="text-button"
                    onClick={() => setModal("share")}
                  >
                    <Users size={16} />
                    邀请朋友
                  </button>
                </div>
                <div className="chat-scroll">
                  <button
                    className="history-button"
                    disabled={!!busy}
                    onClick={async () => {
                      try {
                        const rows = await action("history", {
                          offset,
                          limit: 50,
                        });
                        setHistory((old) => [...rows, ...old]);
                        setOffset((old) => old + rows.length);
                        if (!rows.length) setNotice("没有更早的消息。");
                      } catch {}
                    }}
                  >
                    加载更早消息
                  </button>
                  {messages.map((message) => (
                    <div
                      className={
                        "chat-message " +
                        (message.sender === wallet?.evm_address ? "own" : "")
                      }
                      key={message.id}
                    >
                      <span className="message-avatar">
                        {(message.nickname || "成员").slice(0, 1)}
                      </span>
                      <div>
                        <div className="message-author">
                          <b>{message.nickname}</b>
                          <code>{short(message.sender, 6)}</code>
                        </div>
                        <button
                          className="bubble"
                          onClick={() => {
                            setSelected(message);
                            setModal("message");
                          }}
                        >
                          {message.body}
                        </button>
                        <div className="message-status">
                          <CheckCircle2 size={12} />
                          已上链 · 区块 #{message.height}
                          <button
                            onClick={() => {
                              setSelected(message);
                              setModal("message");
                            }}
                          >
                            查看记录
                          </button>
                        </div>
                      </div>
                    </div>
                  ))}
                  {pending.map((item: Row) => (
                    <div className="chat-message own" key={item.hash}>
                      <span className="message-avatar">我</span>
                      <div>
                        <button
                          className="bubble pending"
                          onClick={() => {
                            setSelected(item);
                            setModal("transaction");
                          }}
                        >
                          {item.body}
                        </button>
                        <div className="message-status">
                          {TxText(item)}
                          {item.state !== "included" ? (
                            <button
                              onClick={() => run("retry", { hash: item.hash })}
                            >
                              重试原交易
                            </button>
                          ) : item.execution_status &&
                            item.sender === wallet?.public_key ? (
                            <button
                              onClick={() => void send(item.body, item.room)}
                            >
                              重新发送
                            </button>
                          ) : null}
                        </div>
                      </div>
                    </div>
                  ))}
                  <div ref={chatEnd} />
                </div>
                <div className="composer">
                  {!s.unlocked ? (
                    <button
                      className="button secondary"
                      onClick={() => setModal("wallet")}
                    >
                      登录钱包
                    </button>
                  ) : null}
                  {!!s.unlocked && fundingText && <div className="composer-funding" role={fundingFailed ? "alert" : "status"}>
                    {fundingPending && <LoaderCircle size={14} className="spin" />}{fundingText}
                    {fundingFailed && <button className="text-button" disabled={!!busy || !s.running || !s.contract_ready}
                      onClick={() => run("funding_claim", {}, "正在重新领取入群代币")}>重试领取</button>}
                  </div>}
                  <textarea
                    aria-label="聊天消息"
                    value={body}
                    onChange={(event) => setBody(event.target.value)}
                    placeholder={
                      !s.contract_ready ? "正在同步聊天室…" : "输入消息…"
                    }
                    onKeyDown={(event) => {
                      if (
                        event.key === "Enter" &&
                        !event.shiftKey &&
                        !event.nativeEvent.isComposing
                      ) {
                        event.preventDefault();
                        if (canSend) void send();
                      }
                    }}
                  />
                  <div className="composer-actions">
                    <span className="composer-hint">
                      {bytes(body)} / 512 字节 · Enter 发送
                    </span>
                    <button
                      className="button primary"
                      disabled={!canSend}
                      onClick={() => void send()}
                    >
                      <Send size={15} />
                      发送消息
                    </button>
                  </div>
                </div>
              </section>
            </div>
          )}
          {network && view === "wallet" && (
            <>
              <div className="two-columns">
                <section className="wallet-card">
                  <span>我的本机账户</span>
                  <div className="wallet-card-top">
                    {(s.wallets || []).length > 1 ? (
                      <select
                        className="wallet-select"
                        aria-label="当前账户"
                        value={s.active_wallet}
                        disabled={!!busy}
                        onChange={(event) =>
                          run("select_wallet", { wallet: event.target.value })
                        }
                      >
                        {s.wallets.map((item: Row) => (
                          <option key={item.id} value={item.id}>
                            {item.name}
                          </option>
                        ))}
                      </select>
                    ) : (
                      <h2>{s.nickname || "我的账户"}</h2>
                    )}
                    <Wallet size={30} />
                  </div>
                  <div className="balance">
                    {s.unlocked ? number(balance) : "待登录"}
                    <span>链上余额</span>
                  </div>
                  <label>收款地址 · Ed25519 公钥</label>
                  <button
                    className="key-copy mono"
                    disabled={!wallet}
                    aria-label="复制收款地址"
                    onClick={() => copy(wallet.public_key)}
                  >
                    <span>{wallet?.public_key || "登录后显示"}</span>
                    <Copy size={15} />
                  </button>
                  <label>EVM 地址</label>
                  <button
                    className="key-copy mono"
                    disabled={!wallet}
                    aria-label="复制 EVM 地址"
                    onClick={() => copy(wallet.evm_address)}
                  >
                    <span>{wallet?.evm_address || "登录后显示"}</span>
                    <Copy size={15} />
                  </button>
                  <div className="wallet-bottom">
                    <span>已确认序号 {wallet?.nonce || "0"}</span>
                  </div>
                  <div className="wallet-manager-actions">
                    <button className="button secondary compact" aria-label="管理钱包" disabled={!!busy} onClick={() => setModal("wallets")}><Wallet size={15} />{s.unlocked ? "管理与切换钱包" : "登录或切换钱包"}</button>
                    {s.unlocked && <button className="button compact wallet-logout" aria-label="退出登录" disabled={!!busy} onClick={() => run("logout", {}, "正在退出钱包")}><LogOut size={15} />退出登录</button>}
                  </div>
                </section>
                <section className="panel padded">
                  <PanelTitle icon={Send} title="普通转账" />
                  <label className="field">
                    收款人公钥
                    <input
                      aria-label="收款人公钥"
                      value={receiver}
                      onChange={(event) =>
                        setReceiver(event.target.value.trim())
                      }
                      placeholder="64 位十六进制公钥"
                    />
                  </label>
                  <label className="field">
                    金额（最小单位）
                    <input
                      aria-label="转账金额"
                      value={amount}
                      onChange={(event) => setAmount(event.target.value)}
                      inputMode="numeric"
                    />
                  </label>
                  <button
                    className="button primary full"
                    disabled={
                      !s.unlocked ||
                      !s.running ||
                      !!busy ||
                      !/^[0-9a-fA-F]{64}$/.test(receiver) ||
                      !/^\d+$/.test(amount) ||
                      BigInt(amount || "0") === 0n
                    }
                    onClick={() =>
                      run("transfer", { receiver, amount }, "正在签名转账")
                    }
                  >
                    <Send size={16} />
                    签名并转账
                  </button>
                </section>
              </div>
              <section className="panel">
                <PanelTitle icon={ArrowUpRight} title="本机发送记录" />
                <Outbox
                  rows={s.outbox || []}
                  onSelect={(item) => {
                    setSelected(item);
                    setModal("transaction");
                  }}
                  onRetry={(hash) => run("retry", { hash })}
                  canRetry={tx => !!s.unlocked && !!s.running && !busy && tx.sender === wallet?.public_key}
                />
              </section>
            </>
          )}
          {network && view === "blocks" && (
            <>
              <div className="search-row">
                <input
                  aria-label="区块高度"
                  placeholder="输入区块高度"
                  value={height}
                  onChange={(event) => setHeight(event.target.value)}
                />
                <button
                  className="button secondary"
                  disabled={!/^\d+$/.test(height) || !!busy}
                  onClick={() => void openBlock(Number(height))}
                >
                  查询区块
                </button>
              </div>
              <section className="panel">
                <PanelTitle icon={Box} title="最近区块" />
                <BlockTable blocks={s.blocks || []} onSelect={openBlock} />
              </section>
              {block && (
                <section className="panel padded">
                  <PanelTitle icon={Layers3} title={`区块 #${block.height}`} />
                  <p className="mono code-line">{block.hash}</p>
                  {(block.transactions || []).map((item: Row) => (
                    <button
                      className="transaction-row"
                      key={item.hash}
                      onClick={() => {
                        setSelected(BlockTransaction(item, block));
                        setModal("transaction");
                      }}
                    >
                      <code>{short(item.hash, 20)}</code>
                      <span>
                        {item.kind === "transfer" ? "转账" : "合约交易"}
                      </span>
                    </button>
                  ))}
                  <div className="pagination">
                    <button
                      disabled={!block.offset}
                      onClick={() =>
                        void openBlock(
                          block.height,
                          Math.max(0, block.offset - 10),
                        )
                      }
                    >
                      上一页
                    </button>
                    <span>
                      {block.offset + 1}–{block.next} / {block.count}
                    </span>
                    <button
                      disabled={block.next >= block.count}
                      onClick={() => void openBlock(block.height, block.next)}
                    >
                      下一页
                    </button>
                  </div>
                </section>
              )}
            </>
          )}
          {network && view === "home" && (
            <>
              <section className="panel padded">
                <PanelTitle icon={Globe2} title={network.title} />
                <p className="mono code-line">
                  创世指纹：{network.genesis_root}
                </p>
                <p className="mono code-line">
                  聊天室合约：{network.contract || "正在部署"}
                </p>
              </section>
              <div className="metrics">
                <Metric
                  icon={Layers3}
                  title="当前区块高度"
                  value={number(s.stats?.height || 0)}
                />
                <Metric
                  icon={Activity}
                  title="累计链上交易"
                  value={number(s.stats?.chain_transactions || 0)}
                />
                <Metric
                  icon={Network}
                  title="对等连接"
                  value={String(peers)}
                />
                <Metric
                  icon={Box}
                  title="本机节点"
                  value={s.running ? "1 / 1" : "0 / 1"}
                />
              </div>
              <section className="panel">
                <PanelTitle icon={Box} title="最近区块" />
                <BlockTable
                  blocks={(s.blocks || []).slice(0, 8)}
                  onSelect={openBlock}
                />
              </section>
            </>
          )}
          {network && view === "network" && (
            <>
              <section className="panel padded">
                <PanelTitle icon={Layers3} title="出块状态" />
                <dl className="consensus-status">
                  <div><dt>出块方式</dt><dd>{s.vdf?.enabled === undefined ? "—" : s.vdf.enabled ? s.vdf.work_election ? "历史 Work 选举" : s.vdf.producer_rotation ? "VDF 轮流出块" : "VDF 竞争出块" : "竞争出块"}</dd></div>
                  {s.vdf?.enabled && <>
                    <div><dt>时间片</dt><dd>{s.vdf.slot_ms} ms</dd></div>
                    {s.vdf.consecutive_blocks > 0 && <>
                      <div><dt>连续出块</dt><dd>{s.vdf.consecutive_blocks} 块</dd></div>
                      <div><dt>出块超时</dt><dd>{s.vdf.producer_timeout_slots} 个时间片</dd></div>
                    </>}
                    <div><dt>已选成员</dt><dd>{s.running && !s.connection_error && Array.isArray(s.vdf.producers) ? `${s.vdf.producers.length} / ${s.vdf.producer_limit}` : "—"}</dd></div>
                    {s.vdf.work_election && <>
                      <div><dt>Work 迭代次数</dt><dd>{number(s.vdf.work_iterations)}</dd></div>
                      <div><dt>历史抽查</dt><dd>{s.vdf.work_groups} 组 × {s.vdf.work_group_size} 周期</dd></div>
                      <div><dt>本地 Work</dt><dd>{s.running ? number(s.vdf.work_stored || 0) : "—"}</dd></div>
                      {s.running && <div><dt>本轮抽查</dt><dd>{s.vdf.work_own_missing_groups > 0 ? `缺 ${s.vdf.work_own_missing_groups} 组` : s.vdf.work_own_ticket_ready ? "可提交" : "等待抽查"}</dd></div>}
                    </>}
                    {s.vdf.producer_rotation && <div><dt>当前生产者</dt><dd className="mono" title={s.running && !s.connection_error ? s.vdf.scheduled_producer || "" : ""}>{s.running && !s.connection_error && s.vdf.scheduled_producer ? short(s.vdf.scheduled_producer, 12) : "—"}</dd></div>}
                  </>}
                </dl>
                {s.vdf?.work_election && s.vdf.work_proof_version === 2 &&
                  <WorkComputeSettings key={network.id} status={s} action={action} />}
              </section>
              <NetworkPanel key={network.id} status={s} action={action} />
              <section className="panel">
                <PanelTitle icon={Network} title="本机节点" />
                <Topology nodes={nodes} />
              </section>
              {nodes.map((node) => (
                <section className="panel padded" key={node.id}>
                  <PanelTitle
                    icon={Box}
                    title="本机节点"
                    right={
                      <span
                        className={"pill " + (node.online ? "teal" : "amber")}
                      >
                        {node.online ? "在线" : "未连接"}
                      </span>
                    }
                  />
                  <div className="node-meta">
                    <span>
                      入口端口 <b>{node.port}</b>
                    </span>
                    <span>
                      区块高度 <b>{node.height || "—"}</b>
                    </span>
                    <code>链头 {short(node.head, 18)}</code>
                  </div>
                  {(node.connections || []).map((peer: Row) => (
                    <div className="peer-row" key={peer.id}>
                      <Globe2 size={16} />
                      <code>
                        {peer.ipv6
                          ? `[${peer.host}]:${peer.port}`
                          : `${peer.host}:${peer.port}`}
                      </code>
                      <span className="pill">
                        {peer.ipv6 ? "IPv6" : "IPv4"}
                      </span>
                      <span>区块高度 {peer.height}</span>
                    </div>
                  ))}
                </section>
              ))}
              <button
                className="button secondary"
                onClick={async () => {
                  try {
                    download(
                      "nornv2-diagnostics.json",
                      await action("diagnostics"),
                    );
                  } catch {}
                }}
              >
                <Download size={16} />
                导出诊断
              </button>
            </>
          )}
        </div>
      </main>
      {notice && (
        <div className="toast" role="status">
          <CheckCircle2 size={18} />
          {notice}
        </div>
      )}
      {busy && (
        <div className="busy-indicator" role="status" aria-label={transition ? "链切换进度" : "当前操作进度"}>
          <LoaderCircle size={18} className="spin" />
          {busy}…
        </div>
      )}
      {modal && (
        <div
          className="modal-backdrop"
          onClick={() => {
            if (!busy) setModal("");
          }}
        >
          <section
            className="modal"
            role="dialog"
            aria-modal="true"
            aria-label={modal === "create" ? "创建链" : modal === "join" ? "加入链" : ["wallet", "wallets"].includes(modal) ? "钱包与登录" : "操作对话框"}
            onClick={(event) => event.stopPropagation()}
          >
            <button
              className="modal-close icon-button"
              aria-label="关闭对话框"
              disabled={!!busy}
              onClick={() => setModal("")}
            >
              <X size={19} />
            </button>
            {(error || externalError) && (
              <div className="alert error" role="alert">
                {error || externalError}
              </div>
            )}
            {modal === "share" && network && <InviteShare key={network.id} status={s} action={action} />}
            {["wallet", "wallets"].includes(modal) && <WalletPanel status={s} busy={!!busy} action={action} onNickname={() => setModal("account")} />}
            {(modal === "create" || modal === "join") && (
              <>
                <span className="modal-icon">
                  <Globe2 size={26} />
                </span>
                <h2>
                  {modal === "join" ? "加入链" : "创建链"}
                </h2>
                {modal === "join" ? (
                  <InviteInput text={invite} setText={value => { setInvite(value); setJoinPreview(null); }} status={s} onPreview={setJoinPreview} />
                ) : (
                  <label className="field">
                    链名称
                    <input
                      aria-label="链名称"
                      value={title}
                      maxLength={80}
                      onChange={(event) => setTitle(event.target.value)}
                    />
                  </label>
                )}
                {modal === "create" && <details>
                  <summary>共识参数</summary>
                  <label className="field">Work 迭代次数<input aria-label="Work 迭代次数" type="number" min={4096} max={100000000} step={1} value={workIterations} onChange={event => setWorkIterations(Number(event.target.value))} /></label>
                  <label className="field">抽查组数<input aria-label="抽查组数" type="number" min={1} max={32} step={1} value={workGroups} onChange={event => setWorkGroups(Number(event.target.value))} /></label>
                  <label className="field">每组周期数<input aria-label="每组周期数" type="number" min={1} max={64} step={1} value={workGroupSize} onChange={event => setWorkGroupSize(Number(event.target.value))} /></label>
                  <div>合计 {Number.isInteger(workGroups * workGroupSize) ? workGroups * workGroupSize : "—"} 个周期</div>
                </details>}
                <label className="field">
                  显示昵称
                  <input
                    aria-label="显示昵称"
                    value={nickname}
                    placeholder={s.nickname || "成员"}
                    onChange={(event) => setNickname(event.target.value)}
                  />
                </label>
                {!s.unlocked && (
                  <label className="field">
                    {s.has_wallet ? "本机账户密码" : "设置本机账户密码"}
                    <input
                      aria-label="账户密码"
                      type="password"
                      autoComplete={
                        s.has_wallet ? "current-password" : "new-password"
                      }
                      value={password}
                      onChange={(event) => setPassword(event.target.value)}
                      placeholder={
                        s.has_wallet ? "输入账户密码" : "至少 8 个字节"
                      }
                    />
                  </label>
                )}
                <button
                  className="button primary full"
                  disabled={
                    !!busy ||
                    (modal === "join" ? !CanJoinPreview(joinPreview, joinPreview?.id || "") : !title.trim() || !validWorkParameters) ||
                    bytes(nickname) > 48 ||
                    (!s.unlocked &&
                      (!password || (!s.has_wallet && bytes(password) < 8)))
                  }
                  onClick={() => void enter(modal === "join")}
                >
                  {modal === "join" ? "连接并加入" : "创建链"}
                  <ArrowRight size={16} />
                </button>
                {modal === "join" && !invite.trim() && <button className="text-button" onClick={() => setModal("create")}>创建自己的聊天室</button>}
              </>
            )}
            {modal === "account" && (
              <>
                <h2>显示昵称</h2>
                <label className="field">
                  昵称
                  <input
                    value={nickname || s.nickname || ""}
                    onChange={(event) => setNickname(event.target.value)}
                  />
                </label>
                <button
                  className="button primary full"
                  disabled={
                    !!busy ||
                    !String(nickname || s.nickname || "").trim() ||
                    bytes(nickname || s.nickname || "") > 48
                  }
                  onClick={async () => {
                    try {
                      await action("nickname", {
                        nickname: nickname || s.nickname,
                      });
                      setModal("");
                    } catch {}
                  }}
                >
                  保存昵称
                </button>
              </>
            )}
            {modal === "message" && inspected && (
              <>
                <h2>消息的链上记录</h2>
                <p>{inspected.body}</p>
                <dl className="details">
                  <dt>发送者</dt>
                  <dd className="mono">{inspected.sender}</dd>
                  <dt>交易哈希</dt>
                  <dd className="mono">{inspected.tx_hash}</dd>
                  <dt>区块高度</dt>
                  <dd>#{inspected.height}</dd>
                  <dt>状态</dt>
                  <dd>已上链</dd>
                </dl>
                <button
                  className="button primary full"
                  onClick={() => {
                    setModal("");
                    void openBlock(inspected.height);
                  }}
                >
                  查看所在区块
                </button>
              </>
            )}
            {modal === "transaction" && transaction && (
              <>
                <h2>交易记录</h2>
                <dl className="details">
                  <dt>交易哈希</dt>
                  <dd className="mono">{transaction.hash}</dd>
                  <dt>状态</dt>
                  <dd>{TxText(transaction)}</dd>
                  <dt>区块高度</dt>
                  <dd>{transaction.height || "等待入块"}</dd>
                  <dt>账户序号</dt>
                  <dd>{transaction.nonce || "—"}</dd>
                </dl>
                <details>
                  <summary>查看原始记录</summary>
                  <pre className="source-code">
                    {JSON.stringify(transaction, null, 2)}
                  </pre>
                </details>
              </>
            )}
          </section>
        </div>
      )}
    </div>
  );
}
