// vfpga_top.v - GridAligner-FBB Lens-Correction-First AXI4-Stream RTL IP
// Pipeline: Brown-Conrady (k1, k2, k3 Q1.16) -> Keystone -> Rotation -> Mosaic -> Bilinear -> Sharpness -> RGB -> XOR Guide
module vfpga_top (
    input  wire        clk,
    input  wire        rst_n,

    // Standard F-BB MMIO register bus (align_ctrl0 @ 0x40007000)
    input  wire [31:0] addr,
    input  wire [31:0] w_data,
    input  wire        w_en,
    output reg  [31:0] r_data,

    // AXI4-Stream Slave (from AXI DMA MM2S)
    input  wire [31:0] s_axis_tdata,
    input  wire        s_axis_tvalid,
    output wire        s_axis_tready,
    input  wire        s_axis_tlast,

    // AXI4-Stream Master (to AXI DMA S2MM)
    output reg  [31:0] m_axis_tdata,
    output reg         m_axis_tvalid,
    input  wire        m_axis_tready,
    output reg         m_axis_tlast
);
    localparam [11:0] IMG_LAST  = 12'd4095;
    localparam [31:0] OOB_PIXEL = 32'h000A101A;

    reg signed [31:0] reg_k1_q16;
    reg signed [31:0] reg_k2_q16;
    reg signed [31:0] reg_k3_q16;
    reg signed [31:0] reg_ks_x_q12;
    reg signed [31:0] reg_ks_y_q12;
    reg signed [31:0] reg_rot_deg;
    reg        [31:0] reg_flags;     // bit 0: bilinear enable, bit 1: XOR crosshair guide
    reg signed [31:0] reg_off_r;     // -128..+127
    reg signed [31:0] reg_off_g;     // -128..+127
    reg signed [31:0] reg_off_b;     // -128..+127
    reg signed [31:0] reg_sharpness; // -16 (blur)..0..+48 (sharpen)
    reg        [2:0]  reg_mosaic;    // 0 (1x1)..4 (16x16)

    wire [2:0] clamped_mosaic = (w_data > 32'd4) ? 3'd4 : w_data[2:0];

    always @(*) begin
        case (addr)
            32'h40007000: r_data = reg_k1_q16;
            32'h40007004: r_data = reg_k2_q16;
            32'h40007008: r_data = reg_k3_q16;
            32'h4000700C: r_data = reg_ks_x_q12;
            32'h40007010: r_data = reg_ks_y_q12;
            32'h40007014: r_data = reg_rot_deg;
            32'h40007018: r_data = reg_flags;
            32'h40007020: r_data = reg_off_r;
            32'h40007024: r_data = reg_off_g;
            32'h40007028: r_data = reg_off_b;
            32'h4000702C: r_data = reg_sharpness;
            32'h40007030: r_data = {29'd0, reg_mosaic};
            default:      r_data = 32'hdeadbeef;
        endcase
    end

    // Quarter-wave Q1.10 sine LUT (0..90 deg -> 0..1024)
    function automatic signed [31:0] sin_q1(input integer deg);
        begin
            case (deg)
                0:  sin_q1 = 0;    1:  sin_q1 = 18;   2:  sin_q1 = 36;   3:  sin_q1 = 54;   4:  sin_q1 = 71;
                5:  sin_q1 = 89;   6:  sin_q1 = 107;  7:  sin_q1 = 125;  8:  sin_q1 = 143;  9:  sin_q1 = 160;
                10: sin_q1 = 178;  11: sin_q1 = 195;  12: sin_q1 = 213;  13: sin_q1 = 230;  14: sin_q1 = 248;
                15: sin_q1 = 265;  16: sin_q1 = 282;  17: sin_q1 = 299;  18: sin_q1 = 316;  19: sin_q1 = 333;
                20: sin_q1 = 350;  21: sin_q1 = 367;  22: sin_q1 = 384;  23: sin_q1 = 400;  24: sin_q1 = 416;
                25: sin_q1 = 433;  26: sin_q1 = 449;  27: sin_q1 = 465;  28: sin_q1 = 481;  29: sin_q1 = 496;
                30: sin_q1 = 512;  31: sin_q1 = 527;  32: sin_q1 = 543;  33: sin_q1 = 558;  34: sin_q1 = 573;
                35: sin_q1 = 587;  36: sin_q1 = 602;  37: sin_q1 = 616;  38: sin_q1 = 630;  39: sin_q1 = 644;
                40: sin_q1 = 658;  41: sin_q1 = 672;  42: sin_q1 = 685;  43: sin_q1 = 698;  44: sin_q1 = 711;
                45: sin_q1 = 724;  46: sin_q1 = 737;  47: sin_q1 = 749;  48: sin_q1 = 761;  49: sin_q1 = 773;
                50: sin_q1 = 784;  51: sin_q1 = 796;  52: sin_q1 = 807;  53: sin_q1 = 818;  54: sin_q1 = 828;
                55: sin_q1 = 839;  56: sin_q1 = 849;  57: sin_q1 = 859;  58: sin_q1 = 868;  59: sin_q1 = 878;
                60: sin_q1 = 887;  61: sin_q1 = 896;  62: sin_q1 = 904;  63: sin_q1 = 912;  64: sin_q1 = 920;
                65: sin_q1 = 928;  66: sin_q1 = 935;  67: sin_q1 = 943;  68: sin_q1 = 949;  69: sin_q1 = 956;
                70: sin_q1 = 962;  71: sin_q1 = 968;  72: sin_q1 = 974;  73: sin_q1 = 979;  74: sin_q1 = 984;
                75: sin_q1 = 989;  76: sin_q1 = 994;  77: sin_q1 = 998;  78: sin_q1 = 1002; 79: sin_q1 = 1005;
                80: sin_q1 = 1008; 81: sin_q1 = 1011; 82: sin_q1 = 1014; 83: sin_q1 = 1016; 84: sin_q1 = 1018;
                85: sin_q1 = 1020; 86: sin_q1 = 1022; 87: sin_q1 = 1023; 88: sin_q1 = 1023; 89: sin_q1 = 1024;
                90: sin_q1 = 1024;
                default: sin_q1 = 0;
            endcase
        end
    endfunction

    function automatic signed [31:0] sin_q10(input signed [31:0] deg_in);
        integer d;
        begin
            d = deg_in;
            while (d < 0)    d = d + 360;
            while (d >= 360) d = d - 360;
            if (d <= 90)       sin_q10 = sin_q1(d);
            else if (d <= 180) sin_q10 = sin_q1(180 - d);
            else if (d <= 270) sin_q10 = -sin_q1(d - 180);
            else               sin_q10 = -sin_q1(360 - d);
        end
    endfunction

    function automatic signed [31:0] cos_q10(input signed [31:0] deg_in);
        begin
            cos_q10 = sin_q10(deg_in + 32'sd90);
        end
    endfunction

    function automatic [7:0] bilerp_ch(
        input [7:0] c00, input [7:0] c10, input [7:0] c01, input [7:0] c11,
        input [7:0] fu,  input [7:0] fv
    );
        reg [31:0] w_fu, w_nfu, w_fv, w_nfv;
        reg [31:0] top_v, bot_v, res;
        begin
            w_fu  = {24'd0, fu};
            w_nfu = 32'd256 - w_fu;
            w_fv  = {24'd0, fv};
            w_nfv = 32'd256 - w_fv;
            top_v = ({24'd0, c00} * w_nfu) + ({24'd0, c10} * w_fu);
            bot_v = ({24'd0, c01} * w_nfu) + ({24'd0, c11} * w_fu);
            res   = ((top_v * w_nfv) + (bot_v * w_fv)) >> 16;
            bilerp_ch = (res > 32'd255) ? 8'd255 : res[7:0];
        end
    endfunction

    function automatic [7:0] sharp_ch(
        input [7:0] c, input [7:0] l, input [7:0] r, input [7:0] u, input [7:0] d,
        input signed [31:0] gain
    );
        reg [9:0]         sum4;
        reg signed [31:0] c_s, avg4, diff, out_v;
        begin
            sum4  = ({2'b00, l} + {2'b00, r} + {2'b00, u} + {2'b00, d}) >> 2;
            c_s   = {24'd0, c};
            avg4  = {22'd0, sum4};
            diff  = c_s - avg4;
            out_v = c_s + ((gain * diff) >>> 4);
            if (out_v < 32'sd0)        sharp_ch = 8'd0;
            else if (out_v > 32'sd255) sharp_ch = 8'd255;
            else                       sharp_ch = out_v[7:0];
        end
    endfunction

    function automatic [7:0] add_signed_ch(input [7:0] c, input signed [31:0] off_s);
        reg signed [31:0] c_s, out_v;
        begin
            c_s   = {24'd0, c};
            out_v = c_s + off_s;
            if (out_v < 32'sd0)        add_signed_ch = 8'd0;
            else if (out_v > 32'sd255) add_signed_ch = 8'd255;
            else                       add_signed_ch = out_v[7:0];
        end
    endfunction

    reg [1:0]  bp_cnt;
    wire       bp_stall = (bp_cnt == 2'b11);
    reg [31:0] frame_buf [0:4095];
    reg        emit_active;
    reg [11:0] wr_idx;
    reg [11:0] rd_idx;

    assign s_axis_tready = !emit_active && !bp_stall;

    // Normalized output coordinates in Q1.10 ([-1024, +992] for 0..63)
    wire signed [63:0] out_x = {58'd0, rd_idx[5:0]};
    wire signed [63:0] out_y = {58'd0, rd_idx[11:6]};
    wire signed [63:0] nx0   = (out_x - 64'sd32) * 64'sd32;
    wire signed [63:0] ny0   = (out_y - 64'sd32) * 64'sd32;

    // Stage 1: Lens-Correction-First (Brown-Conrady k1*r^2 + k2*r^4 + k3*r^6)
    wire signed [63:0] r2_q10  = (nx0 * nx0 + ny0 * ny0) >>> 10;
    wire signed [63:0] r4_q10  = (r2_q10 * r2_q10) >>> 10;
    wire signed [63:0] r6_q10  = (r4_q10 * r2_q10) >>> 10;
    wire signed [63:0] k1_64   = {{32{reg_k1_q16[31]}}, reg_k1_q16};
    wire signed [63:0] k2_64   = {{32{reg_k2_q16[31]}}, reg_k2_q16};
    wire signed [63:0] k3_64   = {{32{reg_k3_q16[31]}}, reg_k3_q16};
    wire signed [63:0] d_poly  = (k1_64 * r2_q10 + k2_64 * r4_q10 + k3_64 * r6_q10) >>> 16;
    wire signed [63:0] dist_q  = 64'sd1024 + d_poly;
    wire signed [63:0] nx1     = (nx0 * dist_q) >>> 10;
    wire signed [63:0] ny1     = (ny0 * dist_q) >>> 10;

    // Stage 2: Projective Keystone (KS_X_Q12, KS_Y_Q12)
    wire signed [63:0] ksx_64  = {{32{reg_ks_x_q12[31]}}, reg_ks_x_q12};
    wire signed [63:0] ksy_64  = {{32{reg_ks_y_q12[31]}}, reg_ks_y_q12};
    wire signed [63:0] sx_q12  = 64'sd4096 + ((ksx_64 * ny1) >>> 10);
    wire signed [63:0] sy_q12  = 64'sd4096 + ((ksy_64 * nx1) >>> 10);
    wire signed [63:0] nx2     = (nx1 * sx_q12) >>> 12;
    wire signed [63:0] ny2     = (ny1 * sy_q12) >>> 12;

    // Stage 3: Rotation (Q1.10 LUT)
    wire signed [31:0] cq_32   = cos_q10(reg_rot_deg);
    wire signed [31:0] sq_32   = sin_q10(reg_rot_deg);
    wire signed [63:0] c_q     = {{32{cq_32[31]}}, cq_32};
    wire signed [63:0] s_q     = {{32{sq_32[31]}}, sq_32};
    wire signed [63:0] nx3     = (nx2 * c_q + ny2 * s_q) >>> 10;
    wire signed [63:0] ny3     = (-nx2 * s_q + ny2 * c_q) >>> 10;

    // Back to Q8 pixel coordinates (256 = 1 pixel)
    wire signed [63:0] u_q8    = (nx3 + 64'sd1024) * 64'sd8;
    wire signed [63:0] v_q8    = (ny3 + 64'sd1024) * 64'sd8;
    wire signed [63:0] u0_s    = u_q8 >>> 8;
    wire signed [63:0] v0_s    = v_q8 >>> 8;
    wire        [7:0]  fu      = u_q8[7:0];
    wire        [7:0]  fv      = v_q8[7:0];

    wire in_bounds = (u0_s >= 64'sd0) && (u0_s < 64'sd64) &&
                     (v0_s >= 64'sd0) && (v0_s < 64'sd64);

    // Stage 4: Mosaic quantization mask (0:1x1, 1:2x2, 2:4x4, 3:8x8, 4:16x16)
    wire [5:0] m_mask = (reg_mosaic == 3'd0) ? 6'b111111 :
                        (reg_mosaic == 3'd1) ? 6'b111110 :
                        (reg_mosaic == 3'd2) ? 6'b111100 :
                        (reg_mosaic == 3'd3) ? 6'b111000 : 6'b110000;
    wire [5:0] u0 = u0_s[5:0] & m_mask;
    wire [5:0] v0 = v0_s[5:0] & m_mask;
    wire [5:0] u1 = (u0 == 6'd63) ? 6'd63 : (u0 + 6'd1);
    wire [5:0] v1 = (v0 == 6'd63) ? 6'd63 : (v0 + 6'd1);

    wire [31:0] p00 = in_bounds ? frame_buf[{v0, u0}]       : OOB_PIXEL;
    wire [23:0] p10 = in_bounds ? frame_buf[{v0, u1}][23:0] : OOB_PIXEL[23:0];
    wire [23:0] p01 = in_bounds ? frame_buf[{v1, u0}][23:0] : OOB_PIXEL[23:0];
    wire [23:0] p11 = in_bounds ? frame_buf[{v1, u1}][23:0] : OOB_PIXEL[23:0];

    // Stage 5: Bilinear Interpolation (active when FLAGS[0]=1 and mosaic==0)
    wire [31:0] bilerp_px = {
        p00[31:24],
        bilerp_ch(p00[23:16], p10[23:16], p01[23:16], p11[23:16], fu, fv),
        bilerp_ch(p00[15:8],  p10[15:8],  p01[15:8],  p11[15:8],  fu, fv),
        bilerp_ch(p00[7:0],   p10[7:0],   p01[7:0],   p11[7:0],   fu, fv)
    };
    wire [31:0] interp_px = (reg_flags[0] && reg_mosaic == 3'd0) ? bilerp_px : p00;

    // Stage 6: 4-neighbor Laplacian Sharpness / Blur
    wire [5:0] nu_l = (u0 == 6'd0)  ? 6'd0  : (u0 - 6'd1);
    wire [5:0] nv_u = (v0 == 6'd0)  ? 6'd0  : (v0 - 6'd1);
    wire [23:0] px_l = in_bounds ? frame_buf[{v0, nu_l}][23:0] : OOB_PIXEL[23:0];
    wire [23:0] px_u = in_bounds ? frame_buf[{nv_u, u0}][23:0] : OOB_PIXEL[23:0];
    wire [31:0] sharp_px = (in_bounds && reg_sharpness != 32'sd0) ? {
        interp_px[31:24],
        sharp_ch(interp_px[23:16], px_l[23:16], p10[23:16], px_u[23:16], p01[23:16], reg_sharpness),
        sharp_ch(interp_px[15:8],  px_l[15:8],  p10[15:8],  px_u[15:8],  p01[15:8],  reg_sharpness),
        sharp_ch(interp_px[7:0],   px_l[7:0],   p10[7:0],   px_u[7:0],   p01[7:0],   reg_sharpness)
    } : interp_px;

    // Stage 7: Signed RGB Offset (-128..+127, clamped to 0..255)
    wire [31:0] rgb_px = {
        sharp_px[31:24],
        add_signed_ch(sharp_px[23:16], reg_off_r),
        add_signed_ch(sharp_px[15:8],  reg_off_g),
        add_signed_ch(sharp_px[7:0],   reg_off_b)
    };

    // Stage 8: Optional XOR Crosshair Guide
    wire        is_guide = reg_flags[1] && ((rd_idx[5:0] == 6'd32) || (rd_idx[11:6] == 6'd32));
    wire [31:0] out_px   = is_guide ? {rgb_px[31:24], (rgb_px[23:0] ^ 24'hFFFFFF)} : rgb_px;

    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            reg_k1_q16    <= 32'sd0;
            reg_k2_q16    <= 32'sd0;
            reg_k3_q16    <= 32'sd0;
            reg_ks_x_q12  <= 32'sd0;
            reg_ks_y_q12  <= 32'sd0;
            reg_rot_deg   <= 32'sd0;
            reg_flags     <= 32'd1; // Bilinear ON, XOR Guide OFF
            reg_off_r     <= 32'sd0;
            reg_off_g     <= 32'sd0;
            reg_off_b     <= 32'sd0;
            reg_sharpness <= 32'sd0;
            reg_mosaic    <= 3'd0;
            bp_cnt        <= 2'd0;
            emit_active   <= 1'b0;
            wr_idx        <= 12'd0;
            rd_idx        <= 12'd0;
            m_axis_tdata  <= 32'd0;
            m_axis_tvalid <= 1'b0;
            m_axis_tlast  <= 1'b0;
        end else begin
            if (w_en) begin
                case (addr)
                    32'h40007000: reg_k1_q16    <= $signed(w_data);
                    32'h40007004: reg_k2_q16    <= $signed(w_data);
                    32'h40007008: reg_k3_q16    <= $signed(w_data);
                    32'h4000700C: reg_ks_x_q12  <= $signed(w_data);
                    32'h40007010: reg_ks_y_q12  <= $signed(w_data);
                    32'h40007014: reg_rot_deg   <= $signed(w_data);
                    32'h40007018: reg_flags     <= w_data;
                    32'h40007020: reg_off_r     <= $signed(w_data);
                    32'h40007024: reg_off_g     <= $signed(w_data);
                    32'h40007028: reg_off_b     <= $signed(w_data);
                    32'h4000702C: reg_sharpness <= $signed(w_data);
                    32'h40007030: reg_mosaic    <= clamped_mosaic;
                    default: ;
                endcase
            end

            bp_cnt <= bp_cnt + 2'd1;

            if (!emit_active) begin
                if (m_axis_tready && m_axis_tvalid) begin
                    m_axis_tvalid <= 1'b0;
                    m_axis_tlast  <= 1'b0;
                end
                if (!bp_stall && s_axis_tvalid) begin
                    frame_buf[wr_idx] <= s_axis_tdata;
                    if (s_axis_tlast || wr_idx == IMG_LAST) begin
                        wr_idx      <= 12'd0;
                        rd_idx      <= 12'd0;
                        emit_active <= 1'b1;
                    end else begin
                        wr_idx <= wr_idx + 12'd1;
                    end
                end
            end else begin
                if (!m_axis_tvalid || m_axis_tready) begin
                    m_axis_tdata  <= out_px;
                    m_axis_tvalid <= 1'b1;
                    m_axis_tlast  <= (rd_idx == IMG_LAST);
                    if (rd_idx == IMG_LAST) begin
                        rd_idx      <= 12'd0;
                        emit_active <= 1'b0;
                    end else begin
                        rd_idx <= rd_idx + 12'd1;
                    end
                end
            end
        end
    end
endmodule
