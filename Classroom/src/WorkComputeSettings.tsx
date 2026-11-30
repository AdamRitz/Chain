import { useEffect, useState } from "react";
import type { Row } from "./api";

export function WorkComputeSettings({ status, action }: {
  status: Row;
  action: (name: string, values?: Row, label?: string) => Promise<any>;
}) {
  const saved = Number(status.vdf?.work_compute_percent ?? 100);
  const [percent, setPercent] = useState(String(saved));
  const [pending, setPending] = useState(false);
  useEffect(() => setPercent(String(saved)), [saved]);
  const value = Number(percent);
  const valid = percent.trim() !== "" && Number.isInteger(value) && value >= 0 && value <= 100;
  return (
    <form className="work-compute-settings" onSubmit={async (event) => {
      event.preventDefault();
      if (!valid || pending) return;
      setPending(true);
      try {
        await action("work_compute_configure", { percent: value }, "保存 Work 计算比例");
      } catch {
      } finally {
        setPending(false);
      }
    }}>
      <label className="field">
        <span>Work 计算比例</span>
        <span className="work-compute-input">
          <input type="number" min="0" max="100" step="1" value={percent} disabled={pending}
            onChange={(event) => setPercent(event.target.value)} />
          <span>%</span>
        </span>
      </label>
      <button className="button secondary" disabled={pending || !valid || value === saved}>
        {pending ? "保存中…" : status.running ? "保存并重启节点" : "保存"}
      </button>
    </form>
  );
}
