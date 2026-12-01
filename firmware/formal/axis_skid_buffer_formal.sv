// axis_skid_buffer_formal: formal harness for axis_skid_buffer (audit/16 S5), read with read_slang.
// Immediate assertions only (no concurrent SVA in this flow); one clock, sync reset in the first cycle.
// The input side is left unconstrained: s_axis_tvalid may drop and the payload may change before
// s_axis_tready, so the proof covers any upstream, not only a well-behaved one.
//
// Properties (prove: k-induction):
//   - output rule: m_axis_tvalid with m_axis_tready low holds tvalid and the whole beat to the next cycle;
//   - nothing lost or made up: beats in flight (in - out) are 0..2 and equal out_valid_q + skid_valid_q;
//   - full rate: m_axis_tvalid exactly when a beat is in flight, s_axis_tready exactly when fewer than 2;
//   - order and data: one beat picked at random (any index, any payload) leaves as the beat with the same
//     index, unchanged; while it waits it is in out_q (next out) or skid_q (one after).
// Cover: the skid register fills, the picked beat leaves through it, input and output fire together.
module axis_skid_buffer_formal (
    input logic clk,
    input logic rst,

    input logic [7:0] s_axis_tdata,
    input logic [0:0] s_axis_tkeep,
    input logic       s_axis_tlast,
    input logic [0:0] s_axis_tuser,
    input logic       s_axis_tvalid,
    input logic       m_axis_tready,
    input logic       pick            // free input: the beat to follow
);
  localparam int unsigned W = 8 + 1 + 1 + 1;

  logic s_axis_tready, m_axis_tvalid, m_axis_tlast;
  logic [7:0] m_axis_tdata;
  logic [0:0] m_axis_tkeep, m_axis_tuser;

  axis_skid_buffer #(
      .DATA_W(8),
      .USER_W(1)
  ) dut (
      .clk          (clk),
      .rst          (rst),
      .s_axis_tdata (s_axis_tdata),
      .s_axis_tkeep (s_axis_tkeep),
      .s_axis_tlast (s_axis_tlast),
      .s_axis_tuser (s_axis_tuser),
      .s_axis_tvalid(s_axis_tvalid),
      .s_axis_tready(s_axis_tready),
      .m_axis_tdata (m_axis_tdata),
      .m_axis_tkeep (m_axis_tkeep),
      .m_axis_tlast (m_axis_tlast),
      .m_axis_tuser (m_axis_tuser),
      .m_axis_tvalid(m_axis_tvalid),
      .m_axis_tready(m_axis_tready)
  );

  logic [W-1:0] s_bus, m_bus;
  logic s_fire, m_fire;
  assign s_bus  = {s_axis_tuser, s_axis_tlast, s_axis_tkeep, s_axis_tdata};
  assign m_bus  = {m_axis_tuser, m_axis_tlast, m_axis_tkeep, m_axis_tdata};
  assign s_fire = s_axis_tvalid && s_axis_tready;
  assign m_fire = m_axis_tvalid && m_axis_tready;

  logic init = 1'b1;  // first cycle: reset is applied
  logic past_ok = 1'b0;  // a cycle after reset exists to look back on
  logic past_stall;
  logic [W-1:0] past_m_bus;

  // Beat counters (mod 16; in flight is at most 2) and the followed beat.
  logic [3:0] in_cnt, out_cnt, in_flight, pos;
  logic armed, done, via_skid;
  logic [3:0] idx;
  logic [W-1:0] val;
  assign in_flight = in_cnt - out_cnt;
  assign pos = idx - out_cnt;  // 0: next out, 1: the one after

  always_ff @(posedge clk) begin
    init       <= 1'b0;
    past_ok    <= !rst;
    past_stall <= m_axis_tvalid && !m_axis_tready;
    past_m_bus <= m_bus;
    if (rst) begin
      in_cnt   <= '0;
      out_cnt  <= '0;
      armed    <= 1'b0;
      done     <= 1'b0;
      via_skid <= 1'b0;
    end else begin
      in_cnt  <= in_cnt + 4'(s_fire);
      out_cnt <= out_cnt + 4'(m_fire);
      if (s_fire && pick && !armed && !done) begin
        armed <= 1'b1;
        idx   <= in_cnt;
        val   <= s_bus;
      end
      if (armed && pos == 4'd1) via_skid <= 1'b1;
      if (m_fire && armed && pos == 4'd0) begin
        armed <= 1'b0;
        done  <= 1'b1;
      end
    end
  end

  always_ff @(posedge clk) begin
    if (init) assume (rst);

    if (!init && !rst) begin
      // nothing lost or made up, full rate
      assert (in_flight <= 4'd2);
      assert (in_flight == 4'(dut.out_valid_q) + 4'(dut.skid_valid_q));
      assert (m_axis_tvalid == (in_flight != 4'd0));
      assert (s_axis_tready == (in_flight != 4'd2));
      // order and data
      if (armed) begin
        assert (pos < in_flight);
        if (pos == 4'd0) assert (dut.out_q == val);
        if (pos == 4'd1) assert (dut.skid_q == val);
        if (m_fire && pos == 4'd0) assert (m_bus == val);
      end
    end
    // output rule
    if (past_ok && !rst && past_stall) begin
      assert (m_axis_tvalid);
      assert (m_bus == past_m_bus);
    end
    if (!init && rst == 1'b0 && past_ok == 1'b0) assert (!m_axis_tvalid);  // first cycle out of reset

    if (!init && !rst) begin
      cover (in_flight == 4'd2);
      cover (done && via_skid);
      cover (s_fire && m_fire && in_flight == 4'd1);
    end
  end
endmodule
