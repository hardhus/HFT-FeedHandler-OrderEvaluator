// cdc_async_fifo_formal: formal harness for cdc_async_fifo (audit/16 S5), read with read_slang, sby multiclock.
// Small instance: DEPTH_LOG2=4 (the least the module allows), SYNC_STAGES=2, in the two builds the core uses:
// COMMIT=0 WR_COUNT=1 (the order mailbox) and COMMIT=1 WR_COUNT=0 (the ring FIFO).
// wr_clk and rd_clk are free inputs: every ratio and phase between them, changing over time, is covered.
// Metastability is not modeled; the gray rule below is what makes that safe (a synchronizer that resolves a
// one-bit change to the old or the new code is the same as a capture an edge earlier or later).
//
// Reset. Registers start at any value. Three modes:
//   - default (prove, cover): rst is high from power-up and released only in the state a long reset leaves
//     (`settled`); POWERUP checks that such a reset gets there. After release rst stays low.
//   - POWERUP (prove): rst held through 2 wr, 6 rd, 6 wr, 6 rd, 6 wr edges in that order, any number of the
//     other clock's edges between (free clocks have no "slower clock", so the module's 2*SYNC_STAGES+2 slow
//     cycles are modeled as ordered edges, twice: a power-up ack may still be high and the request then waits
//     for it); at the end the state is `settled`, from any power-up state.
//   - RUNTIME_RST (bmc): after the release rst is free, pulses of any length at any time, also during a
//     reset handshake. Words carry serial numbers (din is assumed to be the write's serial).
// Inputs are otherwise unconstrained: wr_en on full, rd_en on empty, commit and rollback at any time (never
// both in one cycle, the module's rule).
//
// Properties, prove (k-induction):
//   - pointers: each gray register is the gray code of its binary one; every synchronizer stage holds the gray
//     code of an older value of the other side's pointer, in order; read <= visible <= commit <= write;
//   - nothing lost or made up: 0..16 words; a read only of a visible (committed) word, a write only with room;
//   - order and data: one word picked at random stays in its slot until read, is dout at the head and is read
//     as the word with its index, unless a rollback dropped it before its commit;
//   - wr_count (WR_COUNT): wr_count is the depth while busy; outside it full == (wr_count == depth) and
//     wr_count is never below the words in the FIFO, so depth - wr_count writes fit;
//   - gray rule: the pointer that crosses to the read side (the walking one with COMMIT) and the read pointer
//     change by at most one bit per edge.
// RUNTIME_RST, bmc: every word read was written (and committed), each read is later than the one before (in
// order, never twice), and a jump over words lands only on the first word after a reset or a rollback (no
// word lost otherwise); wr_count as above.
module cdc_async_fifo_formal #(
    parameter bit COMMIT = 1'b0,
    parameter bit WR_COUNT = 1'b1,
    parameter bit POWERUP = 1'b0,
    parameter bit RUNTIME_RST = 1'b0,
    parameter bit TAGS = 1'b0,  // RUNTIME_RST bmc: words carry serial numbers
    parameter int unsigned W = TAGS ? 8 : 4  // 8: room for a serial number per word
) (
    input logic         wr_clk,
    input logic         rd_clk,
    input logic         rst,
    input logic         wr_en,
    input logic [W-1:0] din,
    input logic         wr_commit,
    input logic         wr_rollback,
    input logic         rd_en,
    input logic         pick         // free input: the word to follow
);
  localparam int unsigned N = 4;

  logic full, overflow, wr_rst_busy, empty, underflow, rd_rst_busy;
  logic [W-1:0] dout;
  logic [N:0] wr_count;

  cdc_async_fifo #(
      .WIDTH      (W),
      .DEPTH_LOG2 (N),
      .SYNC_STAGES(2),
      .IMPL       ("portable"),
      .COMMIT     (COMMIT),
      .WR_COUNT   (WR_COUNT)
  ) dut (
      .rst        (rst),
      .wr_clk     (wr_clk),
      .wr_en      (wr_en),
      .din        (din),
      .wr_commit  (wr_commit),
      .wr_rollback(wr_rollback),
      .full       (full),
      .overflow   (overflow),
      .wr_rst_busy(wr_rst_busy),
      .wr_count   (wr_count),
      .rd_clk     (rd_clk),
      .rd_en      (rd_en),
      .dout       (dout),
      .empty      (empty),
      .underflow  (underflow),
      .rd_rst_busy(rd_rst_busy)
  );

  function automatic logic [N:0] g2b(input logic [N:0] g);
    g2b[N] = g[N];
    for (int i = N - 1; i >= 0; i--) g2b[i] = g2b[i+1] ^ g[i];
  endfunction

  function automatic logic [N:0] b2g(input logic [N:0] b);
    return b ^ (b >> 1);
  endfunction

  // a <= b <= c on the pointer circle (all within one FIFO depth of a)
  function automatic logic ordered(input logic [N:0] a, input logic [N:0] b, input logic [N:0] c);
    return (b - a) <= (c - a);
  endfunction

  // ---- the design's state ----
  logic [N:0] wbin, rbin, cbin, vbin, wgray, rgray, vgray, wcross;
  logic [N:0] wsync0, wsync1, rsync0, rsync1;  // raw synchronizer stages (gray)
  logic [N:0] w0, w1, r0, r1;  // decoded: w* = visible write pointer on the read side
  logic [N:0] vis;  // the write pointer the read side may see: the walking one with COMMIT
  logic wr_fire, rd_fire, wr_clr, req_q, req_s, ack_q, ack_s, rq0, aq0, commit_ok, rollback_ok;
  assign wbin        = dut.g_portable.wbin_q;
  assign rbin        = dut.g_portable.rbin_q;
  assign cbin        = dut.g_portable.cbin_q;
  assign vbin        = dut.g_portable.vbin_q;
  assign wgray       = dut.g_portable.wgray_q;
  assign rgray       = dut.g_portable.rgray_q;
  assign vgray       = dut.g_portable.vgray_q;
  assign wcross      = dut.g_portable.wcross;
  assign wsync0      = dut.g_portable.u_wptr_sync.sync_q[0];
  assign wsync1      = dut.g_portable.u_wptr_sync.sync_q[1];
  assign rsync0      = dut.g_portable.u_rptr_sync.sync_q[0];
  assign rsync1      = dut.g_portable.u_rptr_sync.sync_q[1];
  assign w0          = g2b(wsync0);
  assign w1          = g2b(wsync1);
  assign r0          = g2b(rsync0);
  assign r1          = g2b(rsync1);
  assign vis         = COMMIT ? vbin : wbin;
  assign wr_fire     = dut.g_portable.wr_fire;
  assign rd_fire     = dut.g_portable.rd_fire;
  assign wr_clr      = dut.g_portable.wr_clr;
  assign req_q       = dut.g_portable.rst_req_q;
  assign rq0         = dut.g_portable.u_req_sync.sync_q[0];
  assign req_s       = dut.g_portable.req_s;
  assign ack_q       = dut.g_portable.ack_q;
  assign aq0         = dut.g_portable.u_ack_sync.sync_q[0];
  assign ack_s       = dut.g_portable.ack_s;
  assign commit_ok   = dut.g_portable.commit_ok;
  assign rollback_ok = dut.g_portable.rollback_ok;

  logic [N:0] count_q;  // WR_COUNT's register (the depth when not built: never looked at)
  if (WR_COUNT) begin : g_count
    assign count_q = dut.g_portable.g_count.count_q;
  end else begin : g_no_count
    assign count_q = 5'd16;
  end

  // The state a long reset leaves: request and ack high all the way, every pointer and synchronizer 0.
  logic settled;
  assign settled = req_q && !dut.g_portable.rst_pend_q && rq0 && req_s && ack_q && aq0 && ack_s
      && wbin == '0 && cbin == '0 && vbin == '0 && wgray == '0 && vgray == '0 && rbin == '0 && rgray == '0
      && wsync0 == '0 && wsync1 == '0 && rsync0 == '0 && rsync1 == '0 && empty && full && count_q == 5'd16;

  // ---- reset environment ----
  logic rst_done = 1'b0;  // the wr edge after the first release
  always_ff @(posedge wr_clk) begin
    if (!rst) rst_done <= 1'b1;
  end

  logic [2:0] pa = '0, pb = '0, pc = '0, pd = '0, pe = '0;  // POWERUP phases (edges counted in order)
  always_ff @(posedge wr_clk) begin
    if (pa != 3'd2) pa <= pa + 1'b1;
    if (pb == 3'd6 && pc != 3'd6) pc <= pc + 1'b1;
    if (pd == 3'd6 && pe != 3'd6) pe <= pe + 1'b1;
  end
  always_ff @(posedge rd_clk) begin
    if (pa == 3'd2 && pb != 3'd6) pb <= pb + 1'b1;
    if (pc == 3'd6 && pd != 3'd6) pd <= pd + 1'b1;
  end

  // POWERUP: a stage of the req/ack chain is clean once its value comes from rst_req_q after the first wr edge
  // (with rst held, rst_req_q only rises), not from its power-up value. Cleanliness walks down the chain.
  logic rq0c = 1'b0, rsc = 1'b0, aqc = 1'b0, aq0c = 1'b0, asc = 1'b0;
  always_ff @(posedge rd_clk) begin
    rq0c <= pa != '0;
    rsc  <= rq0c;
    aqc  <= rsc;
  end
  always_ff @(posedge wr_clk) begin
    aq0c <= aqc;
    asc  <= aq0c;
  end

  always_comb begin
    if (POWERUP) begin
      assume (rst);
      if (pe == 3'd6) assert (settled);
      cover (pe == 3'd6);  // the sequence is reachable (the assert is not vacuous)
      // k-induction: what each counted edge has settled, whatever the other clock did meanwhile
      assert (pa <= 3'd2 && pb <= 3'd6 && pc <= 3'd6 && pd <= 3'd6 && pe <= 3'd6);
      assert ((pb == '0 || pa == 3'd2) && (pc == '0 || pb == 3'd6) && (pd == '0 || pc == 3'd6) && (pe == '0 || pd == 3'd6));
      assert ((!asc || aq0c) && (!aq0c || aqc) && (!aqc || rsc) && (!rsc || rq0c) && (!rq0c || pa != '0));
      // among clean stages the older value is 1 only if the newer one is (rst_req_q only rises)
      if (rq0c) assert (!rq0 || req_q);
      if (rsc) assert (!req_s || rq0);
      if (aqc) assert (!ack_q || req_s);
      if (aq0c) assert (!aq0 || ack_q);
      if (asc) assert (!ack_s || aq0);
      if (pa != '0) assert (req_q || dut.g_portable.rst_pend_q);
      if (pa == 3'd2) assert (wbin == '0 && cbin == '0 && vbin == '0 && wgray == '0 && vgray == '0 && full && count_q == 5'd16);
      if (pb >= 3'd1) assert (rq0c && wsync0 == '0);
      if (pb >= 3'd2) assert (rsc && wsync1 == '0);
      if (pb >= 3'd3) assert (aqc);
      if (pc >= 3'd1) assert (aq0c);
      if (pc >= 3'd2) assert (asc);
      if (pc >= 3'd3) assert (req_q);  // a waiting request started: every clean stage, ack_s too, was 0
      if (pc >= 3'd4) assert (!dut.g_portable.rst_pend_q);
      if (pd >= 3'd1) assert (rq0);
      if (pd >= 3'd2) assert (req_s);
      if (pd >= 3'd3) assert (ack_q && rbin == '0 && rgray == '0 && empty);
      if (pe >= 3'd1) assert (aq0 && rsync0 == '0);
      if (pe >= 3'd2) assert (ack_s && rsync1 == '0);
    end else begin
      if (!rst_done && !rst) assume (settled);
      if (rst_done && !RUNTIME_RST) assume (!rst);
    end
    if (COMMIT) assume (!(wr_commit && wr_rollback));
  end

  // ---- previous values at each side's own edge ----
  logic [N:0] wbin_prev, vbin_prev, rbin_prev, r1_prev, wcross_prev, rgray_prev;
  logic wclr_prev = 1'b1, req_prev = 1'b1;  // the previous edge was in the reset (or none yet)
  // The write side's pointers before the clear of the running request: the read side may still read that
  // epoch's words until its own reset (the old epoch). They follow the live pointers outside a request (a reset
  // waiting in a fall clears only pointers that are 0 already).
  logic [N:0] owbin, ocbin, ovis;
  always_ff @(posedge wr_clk) begin
    wbin_prev   <= wbin;
    vbin_prev   <= vbin;
    r1_prev     <= r1;
    wcross_prev <= wcross;
    wclr_prev   <= wr_clr || !rst_done;
    if (!req_q || (!rst && ack_s)) begin  // outside a request, or at the edge that ends it
      owbin <= dut.g_portable.wbin_next;
      ocbin <= commit_ok ? dut.g_portable.wbin_next : cbin;
      ovis  <= COMMIT ? dut.g_portable.vbin_next : dut.g_portable.wbin_next;
    end
  end
  always_ff @(posedge rd_clk) begin
    rbin_prev  <= rbin;
    rgray_prev <= rgray;
    req_prev   <= req_s || !rst_done;
  end

  // ---- the reset handshake's phase ----
  // The chain req_q -> rq0 -> req_s -> ack_q -> aq0 -> ack_s holds one wave: rising (ones from the front,
  // rise = req_q) or falling (zeros from the front, fall = ack_s and not req_q); idle when all 0. In a rise the
  // write side clears at its first edge (wcl) and the read side at its first edge with req_s (rcl = ack_q);
  // between the two only one side is in the new epoch (mismatch). In the old epoch (write side cleared, read
  // side not yet) the read side still reads the words written before the reset.
  logic rise, fall, idle, wcl, rcl, mismatch, old_epoch;
  logic [N:0] ew, ec, ev;  // the write side as the read side's epoch sees it
  assign rise      = req_q;
  assign fall      = !req_q && ack_s;
  assign idle      = !req_q && !ack_s;
  assign wcl       = rise && wclr_prev;
  assign rcl       = rise && ack_q;
  assign mismatch  = wcl != rcl;
  assign old_epoch = wcl && !rcl;
  assign ew        = old_epoch ? owbin : wbin;
  assign ec        = old_epoch ? ocbin : cbin;
  assign ev        = old_epoch ? ovis : vis;

  // ---- the followed word (prove): armed on the write side, done or gone on the read side ----
  logic armed = 1'b0, dropped = 1'b0, done = 1'b0, rgone = 1'b0;
  logic reused = 1'b0;  // after a drop: its slot written again (or the write side cleared)
  logic [N:0] idx;
  logic [W-1:0] val;
  always_ff @(posedge wr_clk) begin
    if (wr_fire && pick && !armed && !rollback_ok) begin
      armed <= 1'b1;
      idx   <= wbin;
      val   <= din;
    end
    // a rollback drops it while it is not committed yet: [cbin, wbin)
    if (armed && rollback_ok && !wr_clr && ordered(cbin, idx, wbin) && idx != wbin) dropped <= 1'b1;
    if (dropped && ((wr_fire && wbin == idx) || wr_clr)) reused <= 1'b1;
  end
  always_ff @(posedge rd_clk) begin
    if (rd_fire && armed && !dropped && !done && rbin == idx) done <= 1'b1;
    if (req_s && armed) rgone <= 1'b1;  // the read side's reset drops it if it was not read yet
  end
  logic following;
  assign following = armed && !dropped && !done && !rgone;

  // ---- RUNTIME_RST: words tagged with their serial number ----
  // A reset drops the unread words written before it, a rollback the uncommitted ones; the next word written
  // after either starts an epoch (ep_start). The write side may leave its reset before the read side's last
  // busy cycle, so the read side's reset does not mark an epoch.
  logic [7:0] wserial = '0, cserial = '0, last_rd, tag;
  logic have_last = 1'b0;
  logic [255:0] ep_start = '0, dead = '0;  // dead: rolled back, never to be read
  assign tag = 8'(dout);
  always_ff @(posedge wr_clk) begin
    if (wr_fire) wserial <= wserial + 1'b1;
    if (wr_clr) begin
      ep_start[wserial] <= 1'b1;  // no writes while clear: wserial is the next one
      cserial           <= wserial;
    end else if (rollback_ok) begin
      ep_start[wserial+8'(wr_fire)] <= 1'b1;
      for (int i = 0; i < 256; i++) begin
        if (8'(i) - cserial < wserial + 8'(wr_fire) - cserial) dead[i] <= 1'b1;
      end
    end else if (commit_ok) begin
      cserial <= wserial + 8'(wr_fire);
    end
  end
  always_ff @(posedge rd_clk) begin
    if (rd_fire && rst_done) begin  // reads before the first release are power-up garbage
      last_rd   <= tag;
      have_last <= 1'b1;
    end
  end

  always_comb begin
    if (TAGS) assume (8'(din) == wserial);

    if (!rst_done) assert (!armed && !dropped && !done && !reused && !rgone);  // no write before the release (rst high)

    // ---- prove: invariants from the release on (rst never again, or rst at any time) ----
    if (rst_done && !POWERUP && !TAGS) begin
      // handshake: one wave in the chain; a waiting reset only while no request runs
      if (req_q) assert ((!rq0 || req_q) && (!req_s || rq0) && (!ack_q || req_s) && (!aq0 || ack_q) && (!ack_s || aq0));
      else assert ((!rq0 || req_s) && (!req_s || ack_q) && (!ack_q || aq0) && (!aq0 || ack_s));
      if (dut.g_portable.rst_pend_q) assert (!req_q);
      // a reset waits only in or right after a fall; right after it, both sides are clear and so is the chain
      if (dut.g_portable.rst_pend_q && idle)
        assert (rbin == '0 && empty && wsync0 == '0 && wsync1 == '0 && rsync0 == '0 && rsync1 == '0);
      if (!RUNTIME_RST) assert (!dut.g_portable.rst_pend_q && !rise);
      // each side cleared while its part of the wave lasts
      if (wclr_prev || fall || dut.g_portable.rst_pend_q || (rise && aq0)) assert (wbin == '0 && cbin == '0 && vbin == '0);
      if (wclr_prev) assert (full && count_q == 5'd16);
      if (!rise || !wclr_prev) assert (owbin == wbin && ocbin == cbin && ovis == vis);
      if (ack_q || fall) assert (rbin == '0 && empty);
      if (fall || (rise && aq0)) assert (rsync0 == '0);
      if (fall || (rise && ack_s)) assert (rsync1 == '0);
      if (fall && !rq0) assert (wsync0 == '0);
      if (fall && !req_s) assert (wsync1 == '0);
      // pointers
      assert (wgray == b2g(wbin) && vgray == b2g(vbin) && rgray == b2g(rbin));
      if (!wclr_prev) begin
        assert (ordered(wbin - 5'd16, r1_prev, r1));
        assert (full == ((wbin - r1_prev) == 5'd16));
        if (WR_COUNT) assert (count_q == wbin - r1_prev);
      end
      if (!mismatch || old_epoch) begin
        assert ((ew - rbin) <= 5'd16);
        if (COMMIT) assert (ordered(rbin, ev, ec) && ordered(rbin, ec, ew));
        else assert (ev == ew);
      end
      if (idle || (rise && !rcl)) assert (ordered(ew - 5'd16, r1, rbin) && ordered(r1, r0, rbin));
      // the read side's view of the write pointer: old-epoch values until its own req arrives
      if (idle || (rise && !rq0)) assert (ordered(rbin, w1, ev) && ordered(w1, w0, ev));
      if (rise && rq0 && !req_s) assert (ordered(rbin, w1, ev) && (ordered(w1, w0, ev) || w0 == '0));
      // nothing lost or made up
      if (!empty && (idle || (rise && !req_s))) assert (rbin != w1);
      if (rd_fire) assert ((idle || (rise && !req_s)) && rbin != ev);  // only a visible (committed) word
      if (wr_fire) assert (idle && (wbin - rbin) < 5'd16);
      // order and data
      if (following) begin
        assert (!rcl && !fall);
        assert (ordered(rbin, idx, ew) && idx != ew);
        assert (dut.g_portable.mem[idx[N-1:0]] == val);
        if (rbin == idx && !empty && (idle || (rise && !req_s))) assert (dout == val);
      end
      // a dropped word stays dropped: at or beyond the write (and commit) pointer until its slot is written again
      if (dropped && !reused) assert (ordered(cbin, wbin, idx) && (idx - cbin) <= 5'd16);
      if (!armed) assert (!dropped);
      if (!dropped) assert (!reused);
    end

    // ---- gray rule (prove and RUNTIME_RST), outside the edges that clear a side ----
    if (rst_done && !POWERUP) begin
      if (!wclr_prev && !wr_clr) begin
        assert ((COMMIT ? vbin - vbin_prev : wbin - wbin_prev) <= 5'd1);
        assert ($countones(wcross ^ wcross_prev) <= 1);
      end
      if (!req_prev && !req_s) begin
        assert ((rbin - rbin_prev) <= 5'd1);
        assert ($countones(rgray ^ rgray_prev) <= 1);
      end
    end

    // ---- wr_count's contract (prove and RUNTIME_RST) ----
    if (WR_COUNT && rst_done && !POWERUP) begin
      if (wr_rst_busy) assert (wr_count == 5'd16);
      else begin
        assert (full == (wr_count == 5'd16));
        assert (wr_count >= wbin - rbin);
      end
    end

    // ---- RUNTIME_RST: tagged reads ----
    if (TAGS && rst_done && rd_fire) begin
      assert (tag < (COMMIT ? cserial : wserial));  // a written (committed) word
      assert (!dead[tag]);  // never a rolled-back one
      if (have_last) begin
        assert (tag > last_rd);  // later than the previous read: in order, never twice
        if (tag != last_rd + 1'b1) assert (ep_start[tag]);  // a jump only over dropped words
      end else begin
        assert (tag == '0 || ep_start[tag]);
      end
    end

    // ---- covers ----
    if (rst_done && !POWERUP) begin
      if (!TAGS) begin
        cover (full && !wr_rst_busy);
        cover (done);
        cover (wr_fire && rd_fire);
        if (COMMIT) cover (dropped);
        if (COMMIT) cover (done && vbin != cbin);  // read while a commit is still walking
        if (WR_COUNT) cover (!wr_rst_busy && wr_count > wbin - rbin);  // count above the level (read unseen)
      end
      if (RUNTIME_RST && !TAGS) begin
        cover (dut.g_portable.rst_pend_q);  // a pulse during a handshake waits
        cover (rd_fire && old_epoch);  // a word of the old epoch read after the write side's reset
        cover (done && rgone);  // the followed word among them
      end
      if (TAGS) begin
        cover (dut.g_portable.rst_pend_q);
        cover (rd_fire && have_last && tag != last_rd + 1'b1);  // reads on both sides of a drop
      end
    end
  end
endmodule
