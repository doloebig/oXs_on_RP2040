#include "pico/stdlib.h"
#include <stdlib.h>
#include "hardware/uart.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "uart_crsf_tx.pio.h"
#include "crsf_out.h"
#include "config.h"
#include "crc.h"
#include "pico/util/queue.h"
#include "MS5611.h"
#include "SPL06.h"
#include "tools.h"
#include "stdio.h"
#include <string.h> // memcpy
#include "param.h"
#include <inttypes.h>
#include "mpu.h"

// Doro: extra CRSF frames that current ExpressLRS and EdgeTX decode
// (frame types and payloads as in ExpressLRS src/include/crsf_protocol.h; idea from pierrotm777/oXs-RP2040-i2c)
//   0x03 GPS date/time   0x0A airspeed   0x0C RPM   0x0D temperature   0x0E cells (prepared for a cell monitor)
#define CRSF_FRAMEIDX_AIRSPEED  6     // index 5 is reserved for CRSF_FRAMEIDX_FLIGHT_MODE (crsf_frames.h)
#define CRSF_FRAMEIDX_RPM       7
#define CRSF_FRAMEIDX_TEMP      8
#define CRSF_FRAMEIDX_GPS_TIME  9
#define CRSF_FRAMEIDX_CELLS    10
#define CRSF_FRAMETYPE_GPS_TIME 0x03
#define CRSF_FRAMETYPE_AIRSPEED 0x0A
#define CRSF_FRAMETYPE_RPM      0x0C
#define CRSF_FRAMETYPE_TEMP     0x0D
#define CRSF_FRAMETYPE_CELLS    0x0E
#define AIRSPEED_FRAME_INTERVAL  250
#define RPM_FRAME_INTERVAL       500
#define TEMP_FRAME_INTERVAL     1000
#define GPS_TIME_FRAME_INTERVAL 1000
#define CELLS_FRAME_INTERVAL     500
#define CRSF_MAX_CELLS            16  // 1 + 16*2 bytes payload fits in the 50 bytes buffer

// Cell monitor hook: a cell monitor driver defines this function (same name) and returns the number of cells
// filled in mv[] (in mV). This weak default means "no cell monitor", so the 0x0E frame is not sent.
__attribute__((weak)) uint8_t getCellVoltages(uint16_t *mv, uint8_t maxCells) { (void) mv; (void) maxCells; return 0; }
static uint16_t crsfCells[CRSF_MAX_CELLS];
static uint8_t crsfCellCount = 0;

#define FRAME_TYPES_MAX 11
uint32_t crsfFrameNextMillis[FRAME_TYPES_MAX] = {0} ; 
uint8_t crsf_last_frame_idx = 0 ;  

extern field fields[];  // list of all telemetry fields and parameters used by Sport

voltageFrameStruct voltageFrame;
  
varioFrameStruct varioFrame;
attitudeFrameStruct attitudeFrame;
baroAltitudeFrameStruct baroAltitudeFrame;

gpsFrameStruct gpsFrame;
extern GPS gps ;

extern CONFIG config;
extern uint8_t debugTlm;
extern MPU mpu;

uint8_t CRSFBuffer[50]; // buffer that contains the frame to be sent (via dma)
uint8_t CRSFBufferLength;


PIO crsfPio = pio0; // we use pio 0; DMA is hardcoded to use it
uint crsfSmTx = 0;  // we use the state machine 0 for Tx; DMA is harcoded to use it (DREQ) 

int crsf_dma_chan;
dma_channel_config c;

GENERIC_CRC8 crsf_crc_out(CRSF_CRC_POLY);

void setupCrsfOut(){
    if (config.pinTlm == 255) return ; // Skip when no telemetry is foreseen 
    // setup the PIO for TX UART
    uint crsfOffsetTx = pio_add_program(crsfPio, &uart_tx_program);
    uart_tx_program_init(crsfPio, crsfSmTx, crsfOffsetTx, config.pinTlm, config.crsfBaudrate);
    // Configure a channel to write the same word (32 bits) repeatedly to PIO0
    // SM0's TX FIFO, paced by the data request signal from that peripheral.
    crsf_dma_chan = dma_claim_unused_channel(true);
    c = dma_channel_get_default_config(crsf_dma_chan);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, DREQ_PIO0_TX0);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    dma_channel_configure(
        crsf_dma_chan,
        &c,
        &pio0_hw->txf[0], // Write address (only need to set this once)
        &CRSFBuffer[0],   // we use always the same buffer             
        0 , // do not yet provide the number of bytes (DMA cycles)
        false             // Don't start yet
    );
    // do not set interrupt on DMA. The main loop will check if DMA is busy before sending    
}


void fillCRSFFrame(){
    static uint8_t crsf_last_frame_idx = 0 ;
    if (config.pinTlm == 255) return ; // skip when Tlm is not foreseen
    if ( dma_channel_is_busy(crsf_dma_chan) )return ; // skip if the DMA is still sending data
    uint32_t _millis = millisRp();
    for (uint8_t i = 0 ; i< FRAME_TYPES_MAX ; i++ ){
         crsf_last_frame_idx++;
         if (crsf_last_frame_idx >= FRAME_TYPES_MAX) crsf_last_frame_idx = 0;
         if ( (_millis >= crsfFrameNextMillis[crsf_last_frame_idx]) && (dataAvailable(crsf_last_frame_idx))) {
            fillOneFrame(crsf_last_frame_idx) ; // if one frame has been filled
            break;  
         }
    }
}


bool dataAvailable(uint8_t idx) {
    switch (idx) {
        case  CRSF_FRAMEIDX_BATTERY_SENSOR : 
            return fields[MVOLT].available || fields[CURRENT].available || fields[CAPACITY].available  ;
        case CRSF_FRAMEIDX_VARIO :
            return fields[VSPEED].available ;    
        case CRSF_FRAMEIDX_ATTITUDE :
            return  fields[PITCH].available || fields[ROLL].available ;           
        case CRSF_FRAMEIDX_GPS :
            return gps.gpsInstalled ;   
            //return gps.gpsInstalled || baro1.baroInstalled ; //gps.GPS_lonAvailable ;  // gps.gpsInstalled || baro1.baroInstalled 
        case CRSF_FRAMEIDX_BARO_ALTITUDE :
            return fields[RELATIVEALT].available ;        
        case CRSF_FRAMEIDX_AIRSPEED :
            return fields[AIRSPEED].available ;
        case CRSF_FRAMEIDX_RPM :
            return fields[RPM].available ;
        case CRSF_FRAMEIDX_TEMP :
            return fields[TEMP1].available || fields[TEMP2].available ;
        case CRSF_FRAMEIDX_GPS_TIME :
            return gps.gpsInstalled && fields[GPS_TIME].available && fields[GPS_DATE].onceAvailable ;
        case CRSF_FRAMEIDX_CELLS :
            crsfCellCount = getCellVoltages(crsfCells, CRSF_MAX_CELLS);
            if (crsfCellCount > CRSF_MAX_CELLS) crsfCellCount = CRSF_MAX_CELLS;
            return crsfCellCount > 0 ;
    }
    return false;
    // to be continue with other frames/data if ELRS support them.
}

void fillBufferU8( uint8_t val){
    CRSFBuffer[CRSFBufferLength++] = val;
}

void fillBufferU16( uint16_t val){
    CRSFBuffer[CRSFBufferLength++] = val >> 8 ;
    CRSFBuffer[CRSFBufferLength++] = val & 0xFF ;
}

void fillBufferI16( int16_t val){
    CRSFBuffer[CRSFBufferLength++] = val >> 8 ;
    CRSFBuffer[CRSFBufferLength++] = val & 0xFF ;
}

void fillBufferU24( uint32_t val){
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 16 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 8 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) (val & 0xFF);
}

void fillBufferI24( int32_t val){
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 16 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 8 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) (val & 0xFF);
}

void fillBufferI32( int32_t val){
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 24 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 16 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) ((val >> 8 )  & 0xFF) ;
    CRSFBuffer[CRSFBufferLength++] = (uint8_t) (val & 0xFF);
}


void fillFrameBattery(uint8_t idx){
    CRSFBufferLength = 0;
    fillBufferU8(CRSF_ADDRESS_CRSF_RECEIVER) ;
    fillBufferU8(CRSF_FRAME_BATTERY_SENSOR_PAYLOAD_SIZE + 2); // + 2 because we add type and crc byte 
    fillBufferU8(CRSF_FRAMETYPE_BATTERY_SENSOR) ;
    if ( fields[MVOLT].value > 0 ) {
        fillBufferU16( (uint16_t) int_round(fields[MVOLT].value , 100)) ; // convert from mV to 0.1V
    } else  fillBufferU16(0) ;
    if ( fields[CURRENT].value > 0 ) {
        fillBufferU16((uint16_t) int_round(fields[CURRENT].value, 100)) ; // convert from mA to 0.1A
    } else fillBufferU16(0);
    if ( fields[CAPACITY].value > 0 ) {
        fillBufferU24( (uint32_t) fields[CAPACITY].value);
    } else fillBufferU24(0);
    //if ( fields[REMAIN].value > 0 ) {
    //    fillBufferU8( (uint8_t) ((fields[REMAIN].value+5) /10 ));  // it is only a uint8_t; to use for a voltage we divide by 10
    //} else fillBufferU8(0);
    fillBufferU8(0); // in this version, field "remain" is not used.  
    //voltageFrame.mVolt = 0X0A01;   // !!!!!!!!!!!!!! to remove
    //voltageFrame.crc = crsf_crc.calc( ((uint8_t *) &voltageFrame) + 2 , CRSF_FRAME_BATTERY_SENSOR_PAYLOAD_SIZE + 1)  ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  
    fillBufferU8(crsf_crc_out.calc( &CRSFBuffer[2] , CRSF_FRAME_BATTERY_SENSOR_PAYLOAD_SIZE + 1) ) ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  
    
    fields[MVOLT].available = false ;
    fields[CURRENT].available = false ;
    fields[CAPACITY].available = false ;
    crsfFrameNextMillis[idx] = millisRp() + VOLTAGE_FRAME_INTERVAL;
    if ( debugTlm == 'Y' ){
        printf("Bat: ");
        for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
        printf("\n");
    }
    dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
    dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;    
}

void fillFrameVario(uint8_t idx){
    //if (! baro1.baroInstalled) return ; // skip when vario is not installed ; not required because data will not be available and so fucntion should not be called    
    CRSFBufferLength = 0;
    fillBufferU8( CRSF_ADDRESS_CRSF_RECEIVER );
    fillBufferU8( CRSF_FRAME_VARIO_PAYLOAD_SIZE + 2 ); // + 2 because we add type and crc byte 
    fillBufferU8( CRSF_FRAMETYPE_VARIO ) ;
    fillBufferI16( (int16_t) fields[VSPEED].value ) ;  // cm/sec
    //printf("vspeed=%d\n", ((int16_t) fields[VSPEED].value) );
    fillBufferU8( crsf_crc_out.calc( &CRSFBuffer[2] , CRSF_FRAME_VARIO_PAYLOAD_SIZE + 1) ) ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  
    fields[VSPEED].available = false ;
    crsfFrameNextMillis[idx] = millisRp() + VARIO_FRAME_INTERVAL;
    if ( debugTlm == 'Y' ){
        printf("Vario: ");
        for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
        printf("\n");
    }
    dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
    dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;    
}

void fillFrameBaroAltitude(uint8_t idx){
    //if (! baro1.baroInstalled) return ; // skip when vario is not installed ; not required because data will not be available and so fucntion should not be called    
    CRSFBufferLength = 0;
    fillBufferU8( CRSF_ADDRESS_CRSF_RECEIVER );
    fillBufferU8( CRSF_FRAME_BARO_ALTITUDE_PAYLOAD_SIZE + 2 ); // + 2 because we add type and crc byte 
    fillBufferU8( CRSF_FRAMETYPE_BARO_ALTITUDE ) ;
    {   // dm + 10000 dm offset; above about 2270 m: bit 15 set and altitude in whole metres (CRSF spec)
        int32_t altDm = (fields[RELATIVEALT].value / 10) + 10000;
        if (altDm < 0) altDm = 0;
        if (altDm < 0x8000) fillBufferU16( (uint16_t) altDm );
        else {
            int32_t altM = fields[RELATIVEALT].value / 100;
            if (altM > 0x7FFE) altM = 0x7FFE;
            fillBufferU16( (uint16_t) (0x8000 | altM) );
        }
    }
    //printf("alt=%f\n", (float) ( (int16_t) ( (fields[RELATIVEALT].value / 10 ) + 10000) )  );
    // in theory, when Alt in dm should be more than about 32000-10000, then value should be negative and in m instead of in dm (and no offset)
    // So when alt is more than 2000m; we can discard this situation
    fillBufferU8( crsf_crc_out.calc( &CRSFBuffer[2] , CRSF_FRAME_BARO_ALTITUDE_PAYLOAD_SIZE + 1) ) ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  
    fields[RELATIVEALT].available = false ;
    crsfFrameNextMillis[idx] = millisRp() + BARO_ALTITUDE_FRAME_INTERVAL;
    if ( debugTlm == 'Y' ){
        printf("Alt: ");
        for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
        printf("\n");
    }
    dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
    dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;    
}

void fillFrameAttitude(uint8_t idx){
    if (mpu.mpuInstalled) {
        CRSFBufferLength = 0;
        fillBufferU8( CRSF_ADDRESS_CRSF_RECEIVER );  
        fillBufferU8( CRSF_FRAME_ATTITUDE_PAYLOAD_SIZE + 2 ); // + 2 because we add type and crc byte 
        fillBufferU8( CRSF_FRAMETYPE_ATTITUDE );
        //if ( fields[PITCH].available ) {
            fillBufferI16( (int16_t) ( (fields[PITCH].value * 1.75) ) ) ; //pitch in 0.01 deg must be converted in 1/10000 of rad )
        //} else {
        //    fillBufferI16( (int16_t) 0);
        //}
        //if ( fields[ROLL].available ) {
            fillBufferI16( (int16_t) ( (fields[ROLL].value * 1.75) ) ) ; //roll  
        //} else {
        //    fillBufferI16( (int16_t) 0);
        //}
        //if ( fields[RPM].available  ) {
        //    fillBufferI16( (int16_t) (fields[RPM].value  )); //= yaw : int16 allows values from -32000 up to +32000; apply SCALE4 if needed
        //} else {
            fillBufferI16( (int16_t) 0);
        //}
        fillBufferU8( crsf_crc_out.calc( &CRSFBuffer[2] , CRSF_FRAME_ATTITUDE_PAYLOAD_SIZE+ 1))  ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  
        //fields[RPM].available = false ;
        //fields[PITCH].available = false ;
        //fields[ROLL].available = false ;
        crsfFrameNextMillis[idx] = millisRp() + ATTITUDE_FRAME_INTERVAL;
            //printf("Attitude: ");
            //for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
            //printf("\n");
            //printf("p r= %d %d\n", (int16_t) (fields[PITCH].value) , (int16_t) (fields[ROLL].value));
        dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
        dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;
    }
}

void fillFrameGps(uint8_t idx){
    CRSFBufferLength = 0;
    fillBufferU8( CRSF_ADDRESS_CRSF_RECEIVER );
    fillBufferU8( CRSF_FRAME_GPS_PAYLOAD_SIZE + 2 ); // + 2 because we add type and crc byte 
    fillBufferU8( CRSF_FRAMETYPE_GPS );
    //if (gps.gpsInstalled) {
        fillBufferI32( fields[LATITUDE].value ); // in degree with 7 decimals
        fillBufferI32( fields[LONGITUDE].value );    // in degree with 7 decimals // (degree / 10`000`000 )
        fillBufferU16( fields[GROUNDSPEED].value * 0.36);  // convert from cm/sec to ( km/h / 10 )
        if ( fields[HEADING].value < 0) {
            fillBufferU16( (uint16_t) (36000 + fields[HEADING].value) );   // Doro: was 36000 - heading      //( degree / 100  ; Ublox conversion from 5 to 2 decimals is done in GPS.cpp
        } else {
            fillBufferU16( (uint16_t) fields[HEADING].value );      //( degree / 100  ; Ublox conversion from 5 to 2 decimals is done in GPS.cpp
        }
        //if ( baro1.baroInstalled ){ // when a vario exist, priority for altitude is given to baro
        //    fillBufferU16( (uint16_t) (1000 + (fields[RELATIVEALT].value / 100) )) ;     
        //} else {
        //    fillBufferU16( (uint16_t) (1000 + fields[ALTITUDE].value / 100 )) ;     //( from mm to m and an offset of 1000 m )
        //}
        fillBufferU16( (uint16_t) (1000 + fields[ALTITUDE].value / 100 )) ;     //( converted to cm in gps.cpp and here from cm to m and an offset of 1000 m )
        // gps.cpp adds 100 to the number of sats when there is a 3D fix (FrSky/SRXL2 convention);
        // CRSF/ELRS expects the real number of satellites, so remove it here.
        fillBufferU8( (uint8_t) (fields[NUMSAT].value % 100) );
        fields[NUMSAT].available = false;
    //} else {
    //    fillBufferI32( 0u );    // lat
    //    fillBufferI32( 0u );    // long
    //    fillBufferU16( (uint16_t) 0 );  // speed
    //    fillBufferU16( (uint16_t) 0 );      // ground course
    //    if ( baro1.baroInstalled ){ // when a vario exist, priority for altitude is given to baro
    //        fillBufferU16( (uint16_t) (1000 + fields[RELATIVEALT].value / 100 )) ;     //( from cm to m And an offset of 1000 )
    //    } else {
    //        fillBufferU16( (uint16_t) 1000 ) ;     //( m ; it is just the offset)
    //    }
    //    fillBufferU8( (uint8_t) 0 );       //( counter for numsat)
    //}
    fillBufferU8( crsf_crc_out.calc( &CRSFBuffer[2] , CRSF_FRAME_GPS_PAYLOAD_SIZE + 1) )  ; // CRC skip 2 bytes( addr of message and frame size); length include type + 6 for payload  

    crsfFrameNextMillis[idx] = millisRp() + GPS_FRAME_INTERVAL;
    //printf("GPS height:%" PRIu32 "\n",gps.GPS_altitude);
    //CRSFBufferLength = sizeof(gpsFrame);
    //
    //memcpy(&CRSFBuffer[0] , &gpsFrame , CRSFBufferLength);
    if ( debugTlm == 'Y' ){
        printf("Gps: ");
        for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
        printf("\n");
    }    
    dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
    dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;    
}

static void crsfSendBuffer(uint32_t interval, uint8_t idx, const char * name){
    fillBufferU8( crsf_crc_out.calc( &CRSFBuffer[2] , CRSFBuffer[1] - 1) ) ; // CRC over type + payload
    crsfFrameNextMillis[idx] = millisRp() + interval;
    if ( debugTlm == 'Y' ){
        printf("%s: ", name);
        for (uint8_t i = 0; i< CRSFBufferLength ; i++) printf( " %02X ", CRSFBuffer[i]);
        printf("\n");
    }
    dma_channel_set_read_addr (crsf_dma_chan, &CRSFBuffer[0], false);
    dma_channel_set_trans_count (crsf_dma_chan, CRSFBufferLength, true) ;
}

static void crsfStartFrame(uint8_t type, uint8_t payloadSize){
    CRSFBufferLength = 0;
    fillBufferU8( CRSF_ADDRESS_CRSF_RECEIVER );
    fillBufferU8( payloadSize + 2 );   // + type + crc
    fillBufferU8( type );
}

static int32_t crsfLimit(int64_t v, int32_t lo, int32_t hi){ return v < lo ? lo : (v > hi ? hi : (int32_t) v); }

// 0x0A : airspeed in 0.1 km/h (oXs: cm/s)
void fillFrameAirspeed(uint8_t idx){
    crsfStartFrame(CRSF_FRAMETYPE_AIRSPEED, 2);
    fillBufferU16( (uint16_t) crsfLimit( ((int64_t) fields[AIRSPEED].value * 36 + 50) / 100, 0, 65535) );
    fields[AIRSPEED].available = false;
    crsfSendBuffer(AIRSPEED_FRAME_INTERVAL, idx, "Airspeed");
}

// 0x0C : source id + RPM as signed 24 bit
void fillFrameRpm(uint8_t idx){
    crsfStartFrame(CRSF_FRAMETYPE_RPM, 4);
    fillBufferU8(0);                       // source 0 = motor 1
    fillBufferU24( (uint32_t) crsfLimit(fields[RPM].value, -8388608, 8388607) & 0xFFFFFF );
    fields[RPM].available = false;
    crsfSendBuffer(RPM_FRAME_INTERVAL, idx, "Rpm");
}

// 0x0D : source id + temperatures in 0.1 deg C (oXs: deg C); TEMP1 = first value, TEMP2 = second value
void fillFrameTemp(uint8_t idx){
    uint8_t count = fields[TEMP2].onceAvailable ? 2 : 1;   // keep the position of TEMP2 stable
    crsfStartFrame(CRSF_FRAMETYPE_TEMP, 1 + 2 * count);
    fillBufferU8(0);                       // source 0
    fillBufferI16( (int16_t) crsfLimit((int64_t) fields[TEMP1].value * 10, -32768, 32767) );
    if (count == 2) fillBufferI16( (int16_t) crsfLimit((int64_t) fields[TEMP2].value * 10, -32768, 32767) );
    fields[TEMP1].available = false;
    fields[TEMP2].available = false;
    crsfSendBuffer(TEMP_FRAME_INTERVAL, idx, "Temp");
}

// 0x03 : GPS date and time (UTC). oXs GPS_DATE = YY MM DD FF, GPS_TIME = HH MM SS 00 (binary bytes)
void fillFrameGpsTime(uint8_t idx){
    uint32_t date = (uint32_t) fields[GPS_DATE].value;
    uint32_t time = (uint32_t) fields[GPS_TIME].value;
    uint8_t yy = date >> 24, mo = (date >> 16) & 0xFF, dd = (date >> 8) & 0xFF;
    uint8_t hh = time >> 24, mi = (time >> 16) & 0xFF, ss = (time >> 8) & 0xFF;
    fields[GPS_TIME].available = false;
    if (yy > 99 || mo < 1 || mo > 12 || dd < 1 || dd > 31 || hh > 23 || mi > 59 || ss > 59) {
        crsfFrameNextMillis[idx] = millisRp() + GPS_TIME_FRAME_INTERVAL;   // invalid: send nothing
        return;
    }
    crsfStartFrame(CRSF_FRAMETYPE_GPS_TIME, 9);
    fillBufferU16(2000 + yy);
    fillBufferU8(mo); fillBufferU8(dd); fillBufferU8(hh); fillBufferU8(mi); fillBufferU8(ss);
    fillBufferU16(0);                      // milliseconds
    crsfSendBuffer(GPS_TIME_FRAME_INTERVAL, idx, "GpsTime");
}

// 0x0E : source id + cell voltages in mV (filled by getCellVoltages() in dataAvailable())
void fillFrameCells(uint8_t idx){
    crsfStartFrame(CRSF_FRAMETYPE_CELLS, 1 + 2 * crsfCellCount);
    fillBufferU8(0);                       // source 0 = battery 1
    for (uint8_t i = 0; i < crsfCellCount; i++) fillBufferU16(crsfCells[i]);
    crsfSendBuffer(CELLS_FRAME_INTERVAL, idx, "Cells");
}

void fillOneFrame(uint8_t idx){
    //printf("frame: %X\n", idx);
    switch (idx) {
        case  CRSF_FRAMEIDX_BATTERY_SENSOR : 
            fillFrameBattery(idx);
            break ;
        case CRSF_FRAMEIDX_VARIO :
            fillFrameVario(idx);
            break ;
        case CRSF_FRAMEIDX_ATTITUDE :
            fillFrameAttitude(idx);
            break;
        case CRSF_FRAMEIDX_GPS :
            fillFrameGps(idx);
            break;
        case CRSF_FRAMEIDX_BARO_ALTITUDE :
            fillFrameBaroAltitude(idx);
            break ;
        case CRSF_FRAMEIDX_AIRSPEED :
            fillFrameAirspeed(idx);
            break ;
        case CRSF_FRAMEIDX_RPM :
            fillFrameRpm(idx);
            break ;
        case CRSF_FRAMEIDX_TEMP :
            fillFrameTemp(idx);
            break ;
        case CRSF_FRAMEIDX_GPS_TIME :
            fillFrameGpsTime(idx);
            break ;
        case CRSF_FRAMEIDX_CELLS :
            fillFrameCells(idx);
            break ;
                           
    } // end switch
}


// a CRSF RC channel frame contains
// 1 byte with CRSF_ADDRESS_FLIGHT_CONTROLLER = 0xC8,
// 1 byte with the payload length + 2 (type and crc) RC_PAYLOAD_LENGTH_PLUS2 = 24
// 1 byte with the type : CRSF_FRAMETYPE_RC_CHANNELS_PACKED = 0x16
// 22 bytes = 16 channels (11 bits)
// 1 byte with the crc

#define CRSF_ADDRESS_FLIGHT_CONTROLLER    0xC8
#define RC_PAYLOAD_LENGTH                   22 // does not include the Type and CRC
#define CRSF_FRAMETYPE_RC_CHANNELS_PACKED 0x16

void printAttitudeFrame(){
    printf("Attitude frame\n");
    printf("  device= 0x%X\n", attitudeFrame.device_addr);
    printf("  size  = 0x%X\n", attitudeFrame.frame_size);
    printf("  type  = 0x%X\n", attitudeFrame.type);
    printf("  pitch = %" PRIi16 "\n" , attitudeFrame.pitch);
    printf("  roll  = %" PRIi16 "\n" , attitudeFrame.roll);
    printf("  yaw   = %" PRIi16 "\n" , attitudeFrame.yaw);
    printf("  crc   = 0x%X\n", attitudeFrame.crc);
}

void printGpsFrame(){
    printf("GPS frame\n");
    printf("  device= 0x%X\n", gpsFrame.device_addr);
    printf("  size  = 0x%X\n", gpsFrame.frame_size);
    printf("  type  = 0x%X\n", gpsFrame.type);
    printf("  lat   = %" PRIi32 "\n" , gpsFrame.latitude);
    printf("  long  = %" PRIi32 "\n" , gpsFrame.longitude);
    printf("  speed = %" PRIu16 "\n" , (uint16_t) gpsFrame.groundspeed);
    printf("  head  = %" PRIu16 "\n" , (uint16_t) gpsFrame.heading);
    printf("  alt   = %" PRIu16 "\n" , (uint16_t) gpsFrame.altitude);
    printf("  numSat= 0x%X\n" , gpsFrame.numSat);
    printf("  crc   = 0x%X\n", gpsFrame.crc);
}

void printBatteryFrame(){
    printf("Battery frame\n");
    printf("  device= 0x%X\n", voltageFrame.device_addr);
    printf("  mvolt = %" PRIu16 "\n" , voltageFrame.mVolt);
    printf("  curr  = %" PRIu16 "\n" , voltageFrame.current);
    printf("  capac = %" PRIu32 "\n" , (uint32_t) voltageFrame.capacity);
    printf("  remain= 0x%X\n" , (uint8_t) voltageFrame.remain);
    printf("  crc   = 0x%X\n", voltageFrame.crc);
}
