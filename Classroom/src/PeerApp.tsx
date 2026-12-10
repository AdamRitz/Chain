import React, { useEffect, useRef, useState } from "react";
import { version } from "../package.json";
import {
  Activity,
  ArrowRight,
  ArrowUpRight,
  Box,
  CheckCircle2,
  Copy,
  Download,
  Globe2,
  Layers3,
  LoaderCircle,
  LogOut,
  MessageCircle,
  MoreHorizontal,
  Network,
  Play,
  Plus,
  Search,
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
    title: "消息",
    icon: MessageCircle,
  },
  {
    id: "wallet",
    title: "钱包",
    icon: Wallet,
  },
  {
    id: "blocks",
    title: "区块",
    icon: Layers3,
  },
  {
    id: "network",
    title: "网络",
    icon: Network,
  },
  {
    id: "home",
    title: "状态",
    icon: Activity,
  },
] as const;
function TxText(tx: Row) {
  if ((tx.receipt?.status ?? tx.execution_status ?? 0) !== 0)
    return "合约执行失败";
  return tx.state === "included"
    ? "已上链"
    : tx.state === "reorganized"
      ? "重新确认中"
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
  const [roomSearch, setRoomSearch] = useState("");
  const actionTicket = useRef(0);
  const chatEnd = useRef<HTMLDivElement>(null);
  useEffect(() => {
    if (!modal || busy) return;
    const close = (event: KeyboardEvent) => {
      if (event.key === "Escape") setModal("");
    };
    window.addEventListener("keydown", close);
    return () => window.removeEventListener("keydown", close);
  }, [modal, busy]);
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
      .catch(() => setError("复制失败"));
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
  const allMessages = MergeMessages(history, s.messages || []);
  const messages = allMessages.filter((item) => item.room === room);
  const roomMessages = new Map<number, Row>();
  for (const message of allMessages) roomMessages.set(message.room, message);
  const visibleRooms = rooms.filter(item => String(item.name).toLocaleLowerCase().includes(roomSearch.trim().toLocaleLowerCase()));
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
      if (joining && !CanJoinPreview(joinPreview, joinPreview?.id || "")) throw Error("正在连接节点");
      if (!joining && !validWorkParameters) throw Error("Work 参数无效，抽查总数最多 256 个周期");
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
        throw Error("地址已更改，请重新连接");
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
      await action("message", { room: target, body: text }, "发送中");
      setBody(drafts.Sent(chainId, text));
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
  const chatting = !!network && view === "chat";
  return (
    <div className="shell">
      <aside className="sidebar">
        <button className="profile-avatar" title={s.nickname || "我的资料"} aria-label="钱包与登录" onClick={() => setModal("wallets")}>
          {s.unlocked ? (s.nickname || "我").slice(0, 1) : <Wallet size={22} />}
          <i className={s.unlocked ? "online" : ""} />
        </button>
        <nav aria-label="主导航">
          {views.map((item) => (
            <button
              key={item.id}
              className={view === item.id ? "nav active" : "nav"}
              aria-label={item.title}
              aria-current={view === item.id ? "page" : undefined}
              title={item.title}
              onClick={() => setView(item.id)}
            >
              <item.icon size={22} />
              <span>{item.title}</span>
            </button>
          ))}
        </nav>
        <div className="sidebar-foot" title={`NornV2 ${version}`}>N</div>
      </aside>
      <main>
        <header className="app-header">
          <div className="header-chain">
            {networks.length ? <select aria-label="选择链" value={network?.id || ""} disabled={!!busy} onChange={event => switchNetwork(event.target.value)}>
              {!network && <option value="">选择链</option>}
              {networks.map(entry => <option key={entry.id} value={entry.id}>{ChainLabel(entry)}</option>)}
            </select> : <strong>NornV2</strong>}
          </div>
          <div className="header-right">
            <span className={"connection " + (s.running ? "connected" : "")} aria-label="链同步状态" role="status">
              <i />
              {s.connection_error
                ? "连接中断"
                : s.running
                  ? ConnectionText(s)
                  : "未连接"}
            </span>
            <details className="header-menu">
              <summary className="icon-button" aria-label="链菜单" title="链菜单"><MoreHorizontal size={21} /></summary>
              <div className="menu-items" onClick={event => event.currentTarget.closest("details")?.removeAttribute("open")}>
                <button disabled={!!busy || s.has_wallet === undefined} onClick={() => { setError(""); setModal("create"); }}><Plus size={16} />创建链</button>
                <button disabled={!!busy || s.has_wallet === undefined} onClick={openJoin}><Globe2 size={16} />加入链</button>
                {network && <button disabled={!!busy} onClick={() => setModal("share")}><Users size={16} />邀请朋友</button>}
                {network && <button disabled={!network.genesis_root} onClick={() => copy(network.genesis_root)}><Copy size={16} />复制链标识</button>}
              </div>
            </details>
          </div>
        </header>
        <div className={chatting ? "content chat-content" : "content"}>
          {network && !chatting && <div className="page-title">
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
                  {s.running ? "停止节点" : "启动节点"}
                </button>
              </div>
            )}
          </div>}
          {(error || externalError) && !modal && (
            <div className="alert error" role="alert">
              <span>{error || externalError}</span>
              <button aria-label="关闭错误" onClick={() => { setError(""); clearExternalError(); }}>
                <X size={16} />
              </button>
            </div>
          )}
          {s.last_error && (
            <div className="alert warning">{s.last_error}</div>
          )}
          {!network && (
            <section className="welcome">
              <div className="welcome-mark"><MessageCircle size={38} /></div>
              <h2>NornV2</h2>
              <div className="welcome-options peer-options">
                <button onClick={() => setModal("create")}>
                  <span className="option-icon">
                    <Globe2 />
                  </span>
                  <b>创建链 <ArrowRight size={17} /></b>
                </button>
                <button onClick={openJoin}>
                  <span className="option-icon blue">
                    <Users />
                  </span>
                  <b>加入链 <ArrowRight size={17} /></b>
                </button>
              </div>
            </section>
          )}
          {network && view === "chat" && (
            <div className="chat-layout peer-chat-layout">
              <aside className="room-panel">
                <div className="room-heading">
                  <h2>消息</h2>
                  {network.chat_version >= 2 && <button className="icon-button" aria-label="新建群聊" title="新建群聊" disabled={!!busy} onClick={() => setModal("room")}><Plus size={20} /></button>}
                </div>
                <label className="room-search"><Search size={15} /><input aria-label="搜索群聊" value={roomSearch} onChange={event => setRoomSearch(event.target.value)} placeholder="搜索群聊" />
                  {roomSearch && <button className="icon-button" aria-label="清除搜索" onClick={() => setRoomSearch("")}><X size={13} /></button>}
                </label>
                <div className="room-list" aria-label="群聊列表">
                {visibleRooms.map((item) => (
                  <button
                    className={room === item.id ? "room active" : "room"}
                    key={item.id}
                    aria-pressed={room === item.id}
                    onClick={() => {
                      setRoom(item.id);
                      setSelected(null);
                    }}
                  >
                    <span className={`room-avatar tone-${Number(item.id) % 4}`}><Users size={21} /></span>
                    <span className="room-preview"><strong>{item.name}</strong><span>{roomMessages.get(item.id)?.body || "暂无消息"}</span></span>
                  </button>
                ))}
                {!visibleRooms.length && <div className="list-empty">{roomSearch ? "没有找到群聊" : "同步中…"}</div>}
                </div>
              </aside>
              <section className="chat-main">
                <div className="chat-top">
                  <div>
                    <h3>
                      {currentRoom?.name || "同步中…"}
                    </h3>
                  </div>
                  <button
                    className="text-button"
                    onClick={() => setModal("share")}
                  >
                    <Users size={16} />
                    邀请
                  </button>
                </div>
                <div className="chat-scroll">
                  {!!messages.length && <button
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
                        if (!rows.length) setNotice("没有更多消息");
                      } catch {}
                    }}
                  >
                    查看更多消息
                  </button>}
                  {!messages.length && !pending.length && <div className="chat-empty"><MessageCircle size={32} /><span>{s.contract_ready ? "暂无消息" : "同步中…"}</span></div>}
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
                      <div className="message-content">
                        <div className="message-author">
                          <b title={message.sender}>{message.nickname || "成员"}</b>
                        </div>
                        <button
                          className="bubble"
                          title="查看消息记录"
                          onClick={() => {
                            setSelected(message);
                            setModal("message");
                          }}
                        >
                          {message.body}
                        </button>
                        <div className="message-status">
                          <button
                            title={`区块 #${message.height}`}
                            onClick={() => {
                              setSelected(message);
                              setModal("message");
                            }}
                          >
                            {message.sender === wallet?.evm_address ? <><CheckCircle2 size={11} />已上链</> : "详情"}
                          </button>
                        </div>
                      </div>
                    </div>
                  ))}
                  {pending.map((item: Row) => (
                    <div className="chat-message own" key={item.hash}>
                      <span className="message-avatar">我</span>
                      <div className="message-content">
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
                              重试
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
                      登录
                    </button>
                  ) : null}
                  {!!s.unlocked && fundingText && <div className="composer-funding" role={fundingFailed ? "alert" : "status"}>
                    {fundingPending && <LoaderCircle size={14} className="spin" />}{fundingText}
                    {fundingFailed && <button className="text-button" disabled={!!busy || !s.running || !s.contract_ready}
                      onClick={() => run("funding_claim", {}, "领取中")}>重试</button>}
                  </div>}
                  <textarea
                    aria-label="聊天消息"
                    value={body}
                    onChange={(event) => setBody(event.target.value)}
                    placeholder={
                      !s.contract_ready ? "同步中…" : "输入消息"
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
                      {bytes(body) > 400 ? `${bytes(body)} / 512 字节` : ""}
                    </span>
                    <button
                      className="button primary"
                      disabled={!canSend}
                      title="Enter 发送 · Shift+Enter 换行"
                      onClick={() => void send()}
                    >
                      <Send size={15} />
                      发送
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
                  <span>我的钱包</span>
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
                      <h2>{s.nickname || "我的钱包"}</h2>
                    )}
                    <Wallet size={30} />
                  </div>
                  <div className="balance">
                    {s.unlocked ? number(balance) : "待登录"}
                    <span>余额</span>
                  </div>
                  <label>收款地址</label>
                  <button
                    className="key-copy mono"
                    disabled={!wallet}
                    aria-label="复制收款地址"
                    onClick={() => copy(wallet.public_key)}
                  >
                    <span>{wallet?.public_key || "登录后显示"}</span>
                    <Copy size={15} />
                  </button>
                  <details className="wallet-address-details"><summary>账户信息</summary>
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
                    <span>账户序号 {wallet?.nonce || "0"}</span>
                  </div>
                  </details>
                  <div className="wallet-manager-actions">
                    <button className="button secondary compact" aria-label="管理钱包" disabled={!!busy} onClick={() => setModal("wallets")}><Wallet size={15} />{s.unlocked ? "管理钱包" : "登录钱包"}</button>
                    {s.unlocked && <button className="button compact wallet-logout" aria-label="退出登录" disabled={!!busy} onClick={() => run("logout", {}, "正在退出钱包")}><LogOut size={15} />退出登录</button>}
                  </div>
                </section>
                <section className="panel padded">
                  <PanelTitle icon={Send} title="转账" />
                  <label className="field">
                    收款地址
                    <input
                      aria-label="收款人公钥"
                      value={receiver}
                      onChange={(event) =>
                        setReceiver(event.target.value.trim())
                      }
                      placeholder="输入收款地址"
                    />
                  </label>
                  <label className="field">
                    金额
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
                      run("transfer", { receiver, amount }, "转账中")
                    }
                  >
                    <Send size={16} />
                    转账
                  </button>
                </section>
              </div>
              <section className="panel">
                <PanelTitle icon={ArrowUpRight} title="交易记录" />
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
              <details className="panel padded consensus-panel">
                <summary>出块参数</summary>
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
              </details>
              <NetworkPanel key={network.id} status={s} action={action} />
              <details className="panel topology-panel">
                <summary>连接拓扑</summary>
                <Topology nodes={nodes} />
              </details>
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
                导出日志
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
            aria-label={modal === "create" ? "创建链" : modal === "join" ? "加入链" : modal === "room" ? "新建群聊" : ["wallet", "wallets"].includes(modal) ? "钱包与登录" : "操作对话框"}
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
            {modal === "room" && network && <>
              <span className="modal-icon"><Users size={24} /></span>
              <h2>新建群聊</h2>
              <form onSubmit={async event => {
                event.preventDefault();
                if (!s.unlocked || !s.running || fundingPending || busy || !roomName.trim() || bytes(roomName) > 96) return;
                try {
                  await action("room", { name: roomName.trim() }, "创建中");
                  setRoomName(""); setModal("");
                } catch {}
              }}>
                <label className="field">群聊名称<input autoFocus aria-label="群聊名称" value={roomName} onChange={event => setRoomName(event.target.value)} placeholder="输入名称" /></label>
                {!s.unlocked && <button type="button" className="text-button" onClick={() => setModal("wallets")}>登录钱包</button>}
                <button className="button primary full" disabled={!s.unlocked || !s.running || fundingPending || !!busy || !roomName.trim() || bytes(roomName) > 96}>创建</button>
              </form>
            </>}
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
                  昵称
                  <input
                    aria-label="显示昵称"
                    value={nickname}
                    placeholder={s.nickname || "成员"}
                    onChange={(event) => setNickname(event.target.value)}
                  />
                </label>
                {!s.unlocked && (
                  <label className="field">
                    {s.has_wallet ? "钱包密码" : "设置密码"}
                    <input
                      aria-label="账户密码"
                      type="password"
                      autoComplete={
                        s.has_wallet ? "current-password" : "new-password"
                      }
                      value={password}
                      onChange={(event) => setPassword(event.target.value)}
                      placeholder={
                        s.has_wallet ? "输入密码" : "至少 8 个字节"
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
                  {modal === "join" ? "加入" : "创建"}
                  <ArrowRight size={16} />
                </button>
                {modal === "join" && !invite.trim() && <button className="text-button" onClick={() => setModal("create")}>创建链</button>}
              </>
            )}
            {modal === "account" && (
              <>
                <h2>修改昵称</h2>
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
                  保存
                </button>
              </>
            )}
            {modal === "message" && inspected && (
              <>
                <h2>消息记录</h2>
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
